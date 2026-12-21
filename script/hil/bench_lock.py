#!/usr/bin/env python3
"""Shared kipp-bench-lock/1 ownership and ESPCars flash evidence.

Hardware requires an explicit held session, including on an otherwise free bench.
Compile-only work and passive USB descriptor inspection do not require a lock.
"""

import argparse
from contextlib import contextmanager, suppress
from datetime import UTC, datetime
import fcntl
from functools import wraps
import json
import os
from pathlib import Path
import re
import secrets
import signal
import socket
import subprocess
import sys
import threading
import unicodedata

SCHEMA = "kipp-bench-lock/1"
OVERRIDE = "ESPCARS_TEST_BENCH_LOCK_DIR"
TOKEN_ENV = "BENCH_LOCK_TOKEN"
RUN_HINT = (
    '.venv/bin/python script/hil/bench_lock.py run --purpose "bench work" '
    "cyan yellow purple -- CMD"
)


class LockError(Exception):
    """Ownership or lock data refusal; CLI exit code 3."""


class _LineRefusal(LockError):
    """The contract specifies the complete stderr line for this refusal."""


def cli_guard(function):
    """Keep lock refusals distinct from reach and evidence failures."""

    @wraps(function)
    def guarded(*args, **kwargs):
        try:
            return function(*args, **kwargs)
        except _LineRefusal as exc:
            print(exc, file=sys.stderr)
            return 3
        except LockError as exc:
            print(f"bench lock: {exc}\nUse: {RUN_HINT}", file=sys.stderr)
            return 3

    return guarded


class HardwareThread(threading.Thread):
    """Return worker ownership refusals to the command's exit-3 handler."""

    lock_error = None

    def run(self):
        try:
            super().run()
        except LockError as exc:
            self.lock_error = exc


def check_threads(threads):
    for thread in threads:
        if thread.lock_error is not None:
            raise thread.lock_error


def directory():
    override = os.environ.get(OVERRIDE)
    return Path(override) if override else Path.home() / ".local/state/kipp-bench"


def announce():
    if os.environ.get(OVERRIDE):
        print(f"bench lock: TEST override {directory()}", file=sys.stderr)


def now():
    return datetime.now(UTC).isoformat(timespec="seconds")


def _one_line(text):
    return "".join(" " if unicodedata.category(char) == "Cc" else char for char in text)


def board_id(board):
    # Import lazily: ports imports this module too. The binding cast stays there.
    from ports import CHIPS, KNOWN_MACS

    names = {name: mac for mac, name in KNOWN_MACS.items() if name in CHIPS}
    if board.lower() in names:
        return names[board.lower()]
    if board.upper() in names.values():
        return board.upper()
    raise LockError(f"{board}: not a rig CAN board — never flash or reset")


def precheck(selectors):
    """Check name/MAC selectors before even enumerating USB; paths come later."""
    from ports import CHIPS, KNOWN_MACS

    announce()
    known = set(CHIPS) | {mac for mac, name in KNOWN_MACS.items() if name in CHIPS}
    selected = [s for s in selectors if s.lower() in known or s.upper() in known]
    if selected:
        require_held(*selected)


def require_port(port):
    """Resolve a raw port passively; never trust a caller's console label."""
    from ports import resolve_board

    announce()
    board = resolve_board(port)
    return require_held(board["name"])


def validate(data):
    if not isinstance(data, dict) or data.get("schema") != SCHEMA:
        raise ValueError(f"unknown schema (expected {SCHEMA})")
    if not isinstance(data.get("held"), list):
        raise ValueError("held is not a list")
    if not isinstance(data.get("left"), dict):
        raise ValueError("left is not an object")
    seen_boards, seen_tokens = set(), set()
    for entry in data["held"]:
        if not isinstance(entry, dict):
            raise ValueError("held entry is not an object")
        # Foreign entries are opaque secrets. The pinned valid example has a
        # 16-character foreign token; generate 16 lower hex, accept nonempty strings.
        for field in ("token", "owner", "started_utc"):
            if not isinstance(entry.get(field), str) or not entry[field]:
                raise ValueError(f"held entry missing/invalid {field}")
        for field in ("purpose", "host"):
            if not isinstance(entry.get(field), str):
                raise ValueError(f"held entry missing/invalid {field}")
        started = datetime.fromisoformat(entry["started_utc"])
        if started.utcoffset() is None:
            raise ValueError("held entry started_utc has no offset")
        if type(entry.get("pid")) is not int:
            raise ValueError("held entry invalid pid")
        boards = entry.get("boards")
        if (
            not isinstance(boards, list)
            or not boards
            or any(
                not isinstance(b, str)
                or not re.fullmatch(r"(?:[0-9A-F]{2}:){5}[0-9A-F]{2}", b)
                for b in boards
            )
            or boards != sorted(set(boards))
        ):
            raise ValueError("held entry invalid boards")
        if seen_boards.intersection(boards) or entry["token"] in seen_tokens:
            raise ValueError("duplicate held board or token")
        seen_boards.update(boards)
        seen_tokens.add(entry["token"])
        extension = entry.get("x_espcars", {})
        if not isinstance(extension, dict) or not isinstance(
            extension.get("flashed", {}), dict
        ):
            raise ValueError("invalid x_espcars flash records")
        if any(
            not isinstance(record, dict)
            for record in extension.get("flashed", {}).values()
        ):
            raise ValueError("invalid flashed record")
    if any(not isinstance(record, dict) for record in data["left"].values()):
        raise ValueError("invalid left record")
    return data


def read():
    path = directory() / "bench.lock"
    try:
        content = path.read_text(encoding="utf-8") if path.exists() else ""
        return (
            validate(json.loads(content))
            if content.strip()
            else {"schema": SCHEMA, "held": [], "left": {}}
        )
    except (OSError, ValueError, TypeError) as exc:
        raise LockError(f"{path}: {exc}") from exc


@contextmanager
def _mutex():
    root = directory()
    try:
        root.mkdir(mode=0o700, parents=True, exist_ok=True)
        with (root / "bench.lock.mutex").open("a", encoding="utf-8") as mutex:
            fcntl.flock(mutex, fcntl.LOCK_EX)
            try:
                yield root
            finally:
                fcntl.flock(mutex, fcntl.LOCK_UN)
    except OSError as exc:
        raise LockError(f"{root / 'bench.lock'}: {exc}") from exc


def _write(root, data):
    temporary = root / f"bench.lock.tmp.{os.getpid()}"
    try:
        with temporary.open("w", encoding="utf-8") as stream:
            json.dump(data, stream, indent=2)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        temporary.replace(root / "bench.lock")
    finally:
        temporary.unlink(missing_ok=True)


@contextmanager
def update():
    with _mutex() as root:
        data = read()
        yield data
        _write(root, data)


def take(boards, *, owner="espcars/bench", purpose, pid=None):
    announce()
    if not owner.startswith("espcars/"):
        raise LockError("owner must start with espcars/")
    if not purpose or "\n" in purpose or "\r" in purpose:
        raise LockError("purpose must be nonempty and one line")
    boards = sorted({board_id(b) for b in boards})
    if not boards:
        raise LockError("take needs at least one board")
    with update() as data:
        for entry in data["held"]:
            overlap = set(boards).intersection(entry["boards"])
            if overlap:
                raise LockError(
                    f"{directory() / 'bench.lock'}: {min(overlap)} held by {_one_line(entry['owner'])}"
                )
        token = secrets.token_hex(8)
        data["held"].append(
            {
                "token": token,
                "owner": owner,
                "purpose": purpose,
                "started_utc": now(),
                "boards": boards,
                "host": socket.gethostname(),
                "pid": os.getpid() if pid is None else pid,
            }
        )
    return token


def _token_refusal(data, token, message):
    if token and not any(entry["token"] == token for entry in data["held"]):
        broken = {
            board: record
            for board, record in data["left"].items()
            if record.get("break_token") == token
        }
        if broken:
            first = next(iter(broken.values()))
            boards = ",".join(sorted(broken))
            message += (
                f" Your entry was broken by {first.get('break_by', 'unknown')} "
                f"at {first.get('released_utc', 'unknown')}: "
                f"{first.get('break_reason', 'unknown')} (boards {boards} left unknown; "
                f"its pid was {first.get('break_pid_state', 'unknown')})."
            )
    return LockError(message)


def holder(data, token=None):
    token = os.environ.get(TOKEN_ENV) if token is None else token
    for entry in data["held"]:
        if token and entry["token"] == token:
            return entry
    raise _token_refusal(
        data, token, f"{directory() / 'bench.lock'}: no entry held by BENCH_LOCK_TOKEN"
    )


def require_held(*boards):
    announce()
    macs = [board_id(b) for b in boards]
    data = read()
    token = os.environ.get(TOKEN_ENV)
    records = {}
    for mac in macs:
        entry = next((e for e in data["held"] if mac in e["boards"]), None)
        if entry is None or not token or entry["token"] != token:
            detail = f"held by {_one_line(entry['owner'])}; " if entry else ""
            raise _token_refusal(
                data,
                token,
                f"{directory() / 'bench.lock'}: {mac} {detail}not held by BENCH_LOCK_TOKEN",
            )
        records[mac] = entry.get("x_espcars", {}).get("flashed", {}).get(mac, {})
    return records


def record_flash(board, *, image="unknown", sha256=None, commit=None):
    mac = board_id(board)
    require_held(board)
    with update() as data:
        entry = holder(data)
        if mac not in entry["boards"]:
            raise LockError(f"{mac}: not held by BENCH_LOCK_TOKEN")
        flashed = entry.setdefault("x_espcars", {}).setdefault("flashed", {})
        flashed[mac] = {
            "image": image,
            "sha256": sha256,
            "commit": commit,
            "flashed_utc": now(),
        }


def release(token=None):
    with update() as data:
        entry = holder(data, token)
        for mac in entry["boards"]:
            record = entry.get("x_espcars", {}).get("flashed", {}).get(mac) or data[
                "left"
            ].get(mac, {})
            data["left"][mac] = {
                "owner": entry["owner"],
                "released_utc": now(),
                "image": record.get("image", "unknown"),
                "sha256": record.get("sha256"),
                "commit": record.get("commit"),
            }
        data["held"].remove(entry)


def _pid_state(entry, host):
    if entry["host"] != host or entry["pid"] <= 0:
        return "unknown"
    try:
        os.kill(entry["pid"], 0)
    except ProcessLookupError:
        return "dead"
    except PermissionError:
        return "alive"
    except (OverflowError, OSError):
        return "unknown"
    return "alive"


def _take_pid(value):
    if value is None:
        session = os.getsid(0)
        return os.getppid() if session == os.getpid() else session

    host = socket.gethostname()
    if re.fullmatch(r"[0-9]+", value):
        try:
            pid = int(value.lstrip("0") or "0")
        except ValueError:
            pass  # Too many digits to represent a live PID.
        else:
            if _pid_state({"host": host, "pid": pid}, host) == "alive":
                return pid
    raise _LineRefusal(
        f"bench lock: --pid {_one_line(value)} is not a live process on {host}; "
        "nothing taken. Pass the pid of the process that keeps the token."
    )


def _record_break(data, entry, reason, pid_state, host):
    record = {
        "owner": entry["owner"],
        "released_utc": now(),
        "image": "unknown",
        "sha256": None,
        "commit": None,
        "break_reason": reason,
        "break_pid_state": pid_state,
        "break_host": entry["host"],
        "break_pid": entry["pid"],
        "break_by": f"{host} pid {os.getppid()}",
        "break_token": entry["token"],
    }
    data["held"].remove(entry)
    for mac in entry["boards"]:
        data["left"][mac] = dict(record)


def break_board(board, reason):
    from ports import FOREIGN_MACS, KNOWN_MACS

    names = {name: mac for mac, name in (KNOWN_MACS | FOREIGN_MACS).items()}
    mac = names.get(board.lower(), board.upper())
    if not re.fullmatch(r"(?:[0-9A-F]{2}:){5}[0-9A-F]{2}", mac):
        raise LockError(f"{board}: break requires a board MAC or known rig name")
    reason = _one_line(reason)
    if not reason.strip():
        raise LockError("break requires a reason")
    host = socket.gethostname()
    with _mutex() as root:
        data = read()
        entry = next((e for e in data["held"] if mac in e["boards"]), None)
        if entry is None:
            raise LockError(f"{mac}: no holder to break")
        pid_state = _pid_state(entry, host)
        if pid_state == "dead":
            _record_break(data, entry, reason, pid_state, host)
            _write(root, data)
        elif not os.isatty(0):
            owner = _one_line(entry["owner"])
            purpose = _one_line(entry["purpose"])
            raise _LineRefusal(
                f"{mac}: not broken: held by {owner} ({purpose}) since {entry['started_utc']}, "
                f"and its pid {entry['pid']} on {entry['host']} is {pid_state}, "
                f"so only a person may break it. Wait until {owner} releases it, "
                f"or ask a person to run break at a terminal and type {mac} to confirm."
            )

    if pid_state != "dead":
        token = entry["token"]
        print(
            f"{mac} is held by {_one_line(entry['owner'])} ({_one_line(entry['purpose'])}) "
            f"since {entry['started_utc']}; its pid {entry['pid']} on {entry['host']} "
            f"is {pid_state}. Type {mac} to break the whole entry: ",
            end="",
            flush=True,
            file=sys.stderr,
        )
        try:
            confirmation = input()
        except EOFError:
            confirmation = ""
        if confirmation.strip().upper() != mac:
            raise _LineRefusal(
                f"{mac}: not broken: the typed text did not match {mac}."
            )
        with update() as data:
            entry = next((e for e in data["held"] if mac in e["boards"]), None)
            if entry is None or entry["token"] != token:
                raise _LineRefusal(
                    f"{mac}: not broken: the entry holding it changed or was released "
                    "while you confirmed. Run break again."
                )
            pid_state = _pid_state(entry, host)
            _record_break(data, entry, reason, pid_state, host)

    print(
        f"broke {_one_line(entry['owner'])} ({_one_line(entry['purpose'])}) "
        f"since {entry['started_utc']}: boards {','.join(entry['boards'])} left unknown; "
        f"its pid {entry['pid']} on {entry['host']} was {pid_state} ({reason})"
    )


def _public_record(record, token_field):
    return {
        key: _one_line(value)
        if key in {"owner", "purpose"} and isinstance(value, str)
        else value
        for key, value in record.items()
        if key != token_field
    }


def status():
    from ports import KNOWN_MACS

    data = read()
    entries = []
    host = socket.gethostname()
    for entry in data["held"]:
        public = _public_record(entry, "token")
        public["board_names"] = {
            b: KNOWN_MACS.get(b, "unknown") for b in entry["boards"]
        }
        pid_state = _pid_state(entry, host)
        if pid_state != "unknown":
            public["pid_alive"] = pid_state == "alive"
        entries.append(public)
    left = {
        board: _public_record(record, "break_token")
        for board, record in data["left"].items()
    }
    return {"schema": SCHEMA, "held": entries, "left": left}


def run(boards, command, *, owner, purpose):
    if TOKEN_ENV in os.environ:
        raise LockError("nested session: BENCH_LOCK_TOKEN is already set")
    token = None
    child = None
    caught = None
    previous = {}

    def forward(signum, _frame):
        nonlocal caught
        caught = signum
        if child is not None:
            with suppress(ProcessLookupError):
                os.killpg(child.pid, signum)

    try:
        for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT):
            previous[signum] = signal.signal(signum, forward)
        # Install handlers before acquisition: an interrupt after os.replace
        # must not strand an entry before take returns its token.
        token = take(boards, owner=owner, purpose=purpose)
        if caught is not None:
            # Interrupted during acquisition: never start CMD; finally releases.
            return 130 if caught == signal.SIGINT else 128 + caught
        child = subprocess.Popen(
            command, env={**os.environ, TOKEN_ENV: token}, start_new_session=True
        )
        if caught is not None:
            forward(caught, None)
        code = child.wait()
        return 130 if caught == signal.SIGINT else (128 - code if code < 0 else code)
    finally:
        # A wrapper failure must not hand the board back while its child is live.
        if child is not None and child.poll() is None:
            forward(signal.SIGTERM, None)
            child.wait()
        try:
            if token is not None:
                release(token)
        finally:
            for signum, handler in previous.items():
                signal.signal(signum, handler)


@cli_guard
def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    show = commands.add_parser("status")
    show.add_argument("--json", action="store_true")
    for action in ("take", "run"):
        sub = commands.add_parser(action)
        sub.add_argument("--owner", default="espcars/bench")
        sub.add_argument("--purpose", required=True)
        if action == "take":
            sub.add_argument(
                "--pid", metavar="N", help="live PID of the process keeping the token"
            )
        sub.add_argument("boards", nargs="+")
    commands.add_parser("release")
    check = commands.add_parser("check", help="check ownership without touching USB")
    check.add_argument("boards", nargs="+")
    manual_break = commands.add_parser("break")
    manual_break.add_argument("--board", required=True)
    manual_break.add_argument("--reason", required=True)
    argv = list(sys.argv[1:] if argv is None else argv)
    command = []
    if argv and argv[0] == "run" and "--" in argv:
        split = argv.index("--")
        command, argv = argv[split + 1 :], argv[:split]
    args = parser.parse_args(argv)
    try:
        if args.action == "status":
            data = status()
            if args.json:
                print(json.dumps(data, indent=2))
            else:
                print(
                    json.dumps(data, indent=2)
                    if data["held"] or data["left"]
                    else "Nothing held; no left records"
                )
        elif args.action == "take":
            token = take(
                args.boards,
                owner=args.owner,
                purpose=args.purpose,
                pid=_take_pid(args.pid),
            )
            print(f"export BENCH_LOCK_TOKEN={token}")
        elif args.action == "check":
            require_held(*args.boards)
        elif args.action == "release":
            release()
        elif args.action == "break":
            break_board(args.board, args.reason)
        else:
            if not command:
                parser.error("run requires -- CMD")
            return run(args.boards, command, owner=args.owner, purpose=args.purpose)
    except ValueError as exc:
        raise LockError(str(exc)) from exc
    return 0


if __name__ == "__main__":
    sys.exit(main())
