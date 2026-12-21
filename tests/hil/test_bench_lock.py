"""Pinned shared-lock interoperability, transactions and process lifecycle tests."""

from datetime import datetime
import hashlib
import json
import multiprocessing
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import sys
import time
from unittest.mock import Mock

import pytest

SCRIPTS = Path(__file__).resolve().parents[2] / "script/hil"
sys.path.insert(0, str(SCRIPTS))
lock = __import__("bench_lock")

FIXTURES = Path(__file__).parent / "fixtures/kipp-bench-lock"
CYAN = "A0:F2:62:45:E0:C0"
YELLOW = "14:C1:9F:8B:24:FC"
PURPLE = "94:B9:7E:E4:80:C0"


def write(data):
    root = lock.directory()
    root.mkdir(parents=True, exist_ok=True)
    (root / "bench.lock").write_text(json.dumps(data), encoding="utf-8")


def example():
    return json.loads(
        (FIXTURES / "bench-lock-example.json").read_text(encoding="utf-8")
    )


def test_write_is_atomic_under_mutex(monkeypatch):
    events = []
    flock, replace, fsync = lock.fcntl.flock, lock.os.replace, lock.os.fsync

    def spy_flock(fd, operation):
        events.append("lock" if operation == lock.fcntl.LOCK_EX else "unlock")
        return flock(fd, operation)

    def spy_fsync(fd):
        events.append("fsync")
        return fsync(fd)

    def spy_replace(source, dest):
        assert source.name == f"bench.lock.tmp.{os.getpid()}"
        assert dest == lock.directory() / "bench.lock"
        assert events == ["lock", "fsync"]
        events.append("replace")
        return replace(source, dest)

    monkeypatch.setattr(lock.fcntl, "flock", spy_flock)
    monkeypatch.setattr(lock.os, "fsync", spy_fsync)
    monkeypatch.setattr(lock.os, "replace", spy_replace)
    lock.take(["cyan"], purpose="atomic")
    assert events == ["lock", "fsync", "replace", "unlock"]
    assert lock.directory().stat().st_mode & 0o777 == 0o700
    assert not list(lock.directory().glob("bench.lock.tmp.*"))
    events.clear()
    lock.read()
    assert not events  # Plain reads do not acquire the mutex.


@pytest.mark.parametrize(
    "name,digest",
    [
        (
            "bench-lock-v1.json",
            "668a4f1e00ef35e9322157c6214ccc6a379f1d67c8ff01bc358b862bd6fa9370",
        ),
        (
            "bench-lock-example.json",
            "10be11c3be98433a686b042ec21f4c80bcdb3a1f322305a0e3871ae8fbba79e2",
        ),
    ],
)
def test_fixture_is_pinned_verbatim(name, digest):
    assert hashlib.sha256((FIXTURES / name).read_bytes()).hexdigest() == digest
    provenance = (FIXTURES / "PROVENANCE.txt").read_text(encoding="utf-8")
    assert (
        digest in provenance
        and "759ce3ca" in provenance
        and f"data/{name}" in provenance
    )


def test_example_parses_and_is_held(monkeypatch):
    write(example())
    monkeypatch.setenv(lock.TOKEN_ENV, "3f9c2a7d10b4e6f1")
    assert set(lock.require_held("cyan", "yellow", "purple")) == {CYAN, YELLOW, PURPLE}
    with pytest.raises(lock.LockError, match="espcars/verify"):
        lock.take(["cyan"], purpose="overlap")


@pytest.mark.parametrize("form", ["absent", "empty", "explicit"])
def test_free_forms_are_equivalent(form):
    if form == "empty":
        lock.directory().mkdir()
        (lock.directory() / "bench.lock").write_text("", encoding="utf-8")
    elif form == "explicit":
        write({"schema": lock.SCHEMA, "held": [], "left": {}})
    assert lock.read() == {"schema": lock.SCHEMA, "held": [], "left": {}}
    assert lock.take(["cyan"], purpose="free")


@pytest.mark.parametrize(
    "reason,content",
    [
        ("unknown_schema", '{"schema":"future", "held":[], "left":{}}'),
        ("garbage", "not JSON"),
        ("held_not_list", '{"schema":"kipp-bench-lock/1", "held":{}, "left":{}}'),
        ("entry_no_token", '{"schema":"kipp-bench-lock/1", "held":[{}], "left":{}}'),
    ],
    ids=lambda value: value if len(value) < 20 else None,
)
def test_fail_closed(reason, content, capsys):
    lock.directory().mkdir()
    path = lock.directory() / "bench.lock"
    path.write_text(content, encoding="utf-8")
    for args in (["take", "--purpose", "test", "cyan"], ["check", "cyan"]):
        assert lock.main(args) == 3
        error = capsys.readouterr().err
        expected = {
            "unknown_schema": "schema",
            "garbage": "Expecting value",
            "held_not_list": "held",
            "entry_no_token": "token",
        }[reason]
        assert expected in error and str(path) in error
        assert path.read_text(encoding="utf-8") == content


@pytest.mark.parametrize(
    "field,value",
    [
        ("boards", []),
        ("boards", [CYAN, CYAN]),
        ("boards", [CYAN.lower()]),
        ("pid", "123"),
        ("started_utc", "yesterday"),
        ("host", None),
        ("purpose", ""),
        ("host", ""),
    ],
)
def test_invalid_entry_fails_closed(field, value):
    data = example()
    data["held"][0][field] = value
    write(data)
    if value == "":
        # Only token, owner and started_utc must be nonempty; purpose and host
        # merely have to be strings, so a foreign entry with them empty is valid.
        assert lock.read()["held"][0][field] == ""
        return
    with pytest.raises(lock.LockError):
        lock.require_held("cyan")
    with pytest.raises(lock.LockError):
        lock.take(["cyan"], purpose="invalid")


def test_take_partial_overlap_takes_nothing():
    lock.take(["cyan"], owner="espcars/first", purpose="first")
    before = (lock.directory() / "bench.lock").read_bytes()
    with pytest.raises(lock.LockError):
        lock.take(["yellow", "cyan"], purpose="overlap")
    assert (lock.directory() / "bench.lock").read_bytes() == before
    lock.take(["yellow"], purpose="disjoint")
    assert len(lock.read()["held"]) == 2


def test_take_names_holder():
    lock.take(["cyan"], owner="espcars/first", purpose="first")
    with pytest.raises(lock.LockError, match=f"{CYAN} held by espcars/first"):
        lock.take(["cyan"], purpose="overlap")


def test_entry_shape():
    token = lock.take(["yellow", "cyan", CYAN.lower()], purpose="shape")
    entry = lock.read()["held"][0]
    assert re.fullmatch("[0-9a-f]{16}", token)
    assert entry == {
        "token": token,
        "owner": "espcars/bench",
        "purpose": "shape",
        "boards": sorted([CYAN, YELLOW]),
        "started_utc": entry["started_utc"],
        "host": socket.gethostname(),
        "pid": os.getpid(),
    }
    assert datetime.fromisoformat(entry["started_utc"]).utcoffset() is not None
    assert "." not in entry["started_utc"]


def contender(root, index, disjoint, barrier, queue):
    for iteration in range(50):
        os.environ[lock.OVERRIDE] = str(Path(root) / str(iteration))
        barrier.wait(timeout=10)
        try:
            lock.take(["yellow" if disjoint and index else "cyan"], purpose="race")
            won = True
        except lock.LockError:
            won = False
        queue.put((iteration, won))
        barrier.wait(timeout=10)


@pytest.mark.parametrize("disjoint", [False, True])
def test_concurrent_take(tmp_path, disjoint):
    # Real processes contend on the shared mutex in every round, not sequential mocks.
    context = multiprocessing.get_context("fork")
    barrier, queue = context.Barrier(2), context.Queue()
    processes = [
        context.Process(
            target=contender, args=(str(tmp_path / "race"), i, disjoint, barrier, queue)
        )
        for i in range(2)
    ]
    for process in processes:
        process.start()
    results = [queue.get(timeout=20) for _ in range(100)]
    for process in processes:
        process.join(timeout=10)
        assert process.exitcode == 0
    for iteration in range(50):
        assert sum(won for n, won in results if n == iteration) == (
            2 if disjoint else 1
        )
        data = json.loads(
            (tmp_path / "race" / str(iteration) / "bench.lock").read_text(
                encoding="utf-8"
            )
        )
        assert len(data["held"]) == (2 if disjoint else 1)


def test_release_writes_left_per_board(held):
    held("cyan", "yellow", "purple")
    lock.record_flash(
        "cyan",
        image="tests/hil/ring-cyan.yaml",
        sha256="a" * 64,
        commit="ESPCars@12345678",
    )
    lock.release()
    data = lock.read()
    assert not data["held"] and set(data["left"]) == {CYAN, YELLOW, PURPLE}
    for record in data["left"].values():
        assert record["owner"].startswith("espcars/")
        assert datetime.fromisoformat(record["released_utc"]).utcoffset() is not None
    assert data["left"][CYAN]["image"] == "tests/hil/ring-cyan.yaml"
    assert data["left"][CYAN]["sha256"] == "a" * 64
    assert data["left"][CYAN]["commit"] == "ESPCars@12345678"


@pytest.mark.parametrize("token", [None, "wrong"])
def test_release_wrong_token(monkeypatch, token):
    lock.take(["cyan"], purpose="test")
    if token:
        monkeypatch.setenv(lock.TOKEN_ENV, token)
    before = (lock.directory() / "bench.lock").read_bytes()
    assert lock.main(["release"]) == 3
    assert (lock.directory() / "bench.lock").read_bytes() == before


def test_fixture_round_trip_keeps_unknown_keys(monkeypatch):
    data = example()
    data["x_foreign"] = {"opaque": [1, 2]}
    data["held"][1]["x_foreign"] = {"keep": True}
    data["left"]["AC:EB:E6:D4:00:CC"]["x_foreign"] = "kept"
    data["left"][CYAN] = {"image": "old", "x_left": 42}
    write(data)
    monkeypatch.setenv(lock.TOKEN_ENV, "3f9c2a7d10b4e6f1")
    lock.record_flash("cyan", image="new")
    assert lock.read()["held"][1] == data["held"][1]
    lock.release()
    after = lock.read()
    assert after["x_foreign"] == data["x_foreign"]
    assert after["held"] == [data["held"][1]]
    assert after["left"]["AC:EB:E6:D4:00:CC"] == data["left"]["AC:EB:E6:D4:00:CC"]
    assert "x_left" not in after["left"][CYAN]


@pytest.mark.parametrize("source", ["recorded", "carried", "unknown"])
def test_release_derivation(held, source):
    held("cyan")
    record = {"image": "known", "sha256": "a" * 64, "commit": "ESPCars@12345678"}
    if source == "recorded":
        lock.record_flash("cyan", **record)
    elif source == "carried":
        with lock.update() as data:
            data["left"][CYAN] = {
                **record,
                "owner": "foreign/session",
                "released_utc": "old",
            }
    lock.release()
    left = lock.read()["left"][CYAN]
    assert {k: left[k] for k in record} == (
        record
        if source != "unknown"
        else {"image": "unknown", "sha256": None, "commit": None}
    )
    assert left["owner"] == "espcars/bench" and left["released_utc"] != "old"


@pytest.mark.parametrize(
    ("host", "pid", "kill_error", "state"),
    [
        ("local", 123, None, "alive"),
        ("local", 123, PermissionError, "alive"),
        ("foreign", 123, None, "unknown"),
        ("local", 0, None, "unknown"),
        ("local", -1, None, "unknown"),
        ("local", 123, OverflowError, "unknown"),
        ("local", 123, OSError, "unknown"),
    ],
)
def test_break_refuses_without_tty(monkeypatch, capsys, host, pid, kill_error, state):
    monkeypatch.setattr(lock.socket, "gethostname", lambda: "local")
    with lock.update() as data:
        entry = example()["held"][0]
        entry.update(host=host, pid=pid, owner="other\nowner", purpose="bench\tpurpose")
        data["held"].append(entry)
    path = lock.directory() / "bench.lock"
    before = path.read_bytes()
    kill = Mock(side_effect=kill_error)
    monkeypatch.setattr(lock.os, "kill", kill)
    monkeypatch.setattr(lock.os, "isatty", lambda fd: False)
    prompt = Mock()
    monkeypatch.setattr("builtins.input", prompt)

    assert lock.main(["break", "--board", "cyan", "--reason", "operator decision"]) == 3
    output = capsys.readouterr()
    assert output.out == ""
    assert output.err == (
        f"{CYAN}: not broken: held by other owner (bench purpose) since {entry['started_utc']}, "
        f"and its pid {pid} on {host} is {state}, so only a person may break it. "
        f"Wait until other owner releases it, or ask a person to run break at a terminal "
        f"and type {CYAN} to confirm.\n"
    )
    assert path.read_bytes() == before
    prompt.assert_not_called()
    if host == "local" and pid > 0:
        kill.assert_called_once_with(pid, 0)
    else:
        kill.assert_not_called()


def test_dead_break_writes_unknown_for_whole_entry(monkeypatch, capsys):
    monkeypatch.setattr(lock.socket, "gethostname", lambda: "local")
    token = lock.take(["cyan", "purple"], purpose="break")
    entry = lock.read()["held"][0]
    lock.take(["yellow"], purpose="other")
    monkeypatch.setattr(lock.os, "getppid", lambda: 42)
    monkeypatch.setattr(lock.os, "isatty", lambda fd: False)
    prompt = Mock()
    monkeypatch.setattr("builtins.input", prompt)
    flock = lock.fcntl.flock
    locked = False

    def track_mutex(fd, operation):
        nonlocal locked
        flock(fd, operation)
        locked = operation == lock.fcntl.LOCK_EX

    def dead(pid, signal):
        assert locked
        assert entry in lock.read()["held"]
        raise ProcessLookupError

    kill = Mock(side_effect=dead)
    monkeypatch.setattr(lock.fcntl, "flock", track_mutex)
    monkeypatch.setattr(lock.os, "kill", kill)
    reason = " operator\nstop\t\x00\x7f\x85 "
    expected_reason = " operator stop     "

    assert lock.main(["break", "--board", CYAN.lower(), "--reason", reason]) == 0
    kill.assert_called_once_with(entry["pid"], 0)
    prompt.assert_not_called()
    data = lock.read()
    assert len(data["held"]) == 1 and data["held"][0]["boards"] == [YELLOW]
    assert set(data["left"]) == {CYAN, PURPLE}
    released = data["left"][CYAN]["released_utc"]
    assert datetime.fromisoformat(released).utcoffset() is not None
    for record in data["left"].values():
        assert record == {
            "owner": entry["owner"],
            "released_utc": released,
            "image": "unknown",
            "sha256": None,
            "commit": None,
            "break_reason": expected_reason,
            "break_pid_state": "dead",
            "break_host": "local",
            "break_pid": entry["pid"],
            "break_by": "local pid 42",
            "break_token": token,
        }
    assert capsys.readouterr().out == (
        f"broke {entry['owner']} (break) since {entry['started_utc']}: "
        f"boards {','.join(entry['boards'])} left unknown; its pid {entry['pid']} "
        f"on local was dead ({expected_reason})\n"
    )
    kill.side_effect = None
    assert "break_token" not in lock.status()["left"][CYAN]


def test_live_break_accepts_lower_case_mac_and_rechecks_liveness(monkeypatch, capsys):
    monkeypatch.setattr(lock.socket, "gethostname", lambda: "local")
    lock.take(["cyan"], purpose="live")
    with lock.update() as data:
        entry = data["held"][0]
        entry.update(owner="espcars/line\nowner", purpose="live\x85purpose")
    assert lock.status()["held"][0]["owner"] == "espcars/line owner"
    assert lock.status()["held"][0]["purpose"] == "live purpose"
    kill = Mock(side_effect=[None, ProcessLookupError])
    monkeypatch.setattr(lock.os, "kill", kill)
    monkeypatch.setattr(lock.os, "isatty", lambda fd: fd == 0)
    prompt = Mock(return_value=f" {CYAN.lower()} ")
    monkeypatch.setattr("builtins.input", prompt)
    capsys.readouterr()

    lock.break_board("cyan", "operator stopped session")

    prompt.assert_called_once_with()
    output = capsys.readouterr()
    assert output.err == (
        f"{CYAN} is held by espcars/line owner (live purpose) since {entry['started_utc']}; "
        f"its pid {entry['pid']} on local is alive. Type {CYAN} to break the whole entry: "
    )
    assert output.out == (
        f"broke espcars/line owner (live purpose) since {entry['started_utc']}: "
        f"boards {CYAN} left unknown; its pid {entry['pid']} on local was dead "
        "(operator stopped session)\n"
    )
    assert [call.args for call in kill.call_args_list] == [(os.getpid(), 0)] * 2
    data = lock.read()
    assert data["held"] == []
    assert data["left"][CYAN]["break_pid_state"] == "dead"
    assert data["left"][CYAN]["owner"] == "espcars/line\nowner"


def test_break_refuses_changed_entry_after_tty_prompt(monkeypatch):
    monkeypatch.setattr(lock.socket, "gethostname", lambda: "local")
    lock.take(["cyan"], purpose="live")
    kill = Mock()
    monkeypatch.setattr(lock.os, "kill", kill)
    monkeypatch.setattr(lock.os, "isatty", lambda fd: fd == 0)
    path = lock.directory() / "bench.lock"
    changed = None

    def replace_entry():
        nonlocal changed
        # The prompt must run outside the mutex.
        with (lock.directory() / "bench.lock.mutex").open("a") as mutex:
            lock.fcntl.flock(mutex, lock.fcntl.LOCK_EX | lock.fcntl.LOCK_NB)
            data = lock.read()
            data["held"][0]["token"] = "replacement-token"
            write(data)
            changed = path.read_bytes()
        return CYAN

    monkeypatch.setattr("builtins.input", replace_entry)
    with pytest.raises(lock.LockError) as refusal:
        lock.break_board("cyan", "operator stopped session")

    assert str(refusal.value) == (
        f"{CYAN}: not broken: the entry holding it changed or was released "
        "while you confirmed. Run break again."
    )

    assert changed is not None and path.read_bytes() == changed
    kill.assert_called_once_with(os.getpid(), 0)


@pytest.mark.parametrize(
    ("reason", "refusal"), [("\n\t\x00 ", "requires a reason"), ("valid", "no holder")]
)
def test_break_refuses_blank_reason_or_no_holder(monkeypatch, reason, refusal):
    write({"schema": lock.SCHEMA, "held": [], "left": {}})
    path = lock.directory() / "bench.lock"
    before = path.read_bytes()
    prompt = Mock()
    kill = Mock()
    monkeypatch.setattr("builtins.input", prompt)
    monkeypatch.setattr(lock.os, "kill", kill)

    with pytest.raises(lock.LockError, match=refusal):
        lock.break_board("cyan", reason)

    assert path.read_bytes() == before
    prompt.assert_not_called()
    kill.assert_not_called()


@pytest.mark.parametrize("command", [["release"], ["check", "cyan"]])
def test_broken_token_refusal_names_the_break(monkeypatch, capsys, command):
    monkeypatch.setattr(lock.socket, "gethostname", lambda: "local")
    token = lock.take(["cyan", "purple"], purpose="broken")
    monkeypatch.setattr(lock.os, "kill", Mock(side_effect=ProcessLookupError))
    monkeypatch.setattr(lock.os, "getppid", lambda: 42)
    lock.break_board("cyan", "operator stopped session")
    released = lock.read()["left"][CYAN]["released_utc"]
    monkeypatch.setenv(lock.TOKEN_ENV, token)
    path = lock.directory() / "bench.lock"
    before = path.read_bytes()

    assert lock.main(command) == 3

    assert (
        f"Your entry was broken by local pid 42 at {released}: operator stopped session "
        f"(boards {PURPLE},{CYAN} left unknown; its pid was dead)."
    ) in capsys.readouterr().err
    assert path.read_bytes() == before


def test_release_after_break_drops_break_fields(monkeypatch):
    lock.take(["cyan"], purpose="broken")
    monkeypatch.setattr(lock.os, "kill", Mock(side_effect=ProcessLookupError))
    lock.break_board("cyan", "operator stopped session")
    assert lock.read()["left"][CYAN]["break_reason"] == "operator stopped session"
    monkeypatch.setenv(lock.TOKEN_ENV, lock.take(["cyan"], purpose="after break"))
    lock.record_flash("cyan", image="tests/hil/ring-cyan.yaml")
    lock.release()
    left = lock.read()["left"][CYAN]
    assert not any(key.startswith("break_") for key in left)
    assert left["image"] == "tests/hil/ring-cyan.yaml"


@pytest.mark.parametrize("json_flag", [[], ["--json"]])
def test_status_hides_tokens(json_flag, capsys):
    write(example())
    assert lock.main(["status", *json_flag]) == 0
    output = capsys.readouterr().out
    for entry in example()["held"]:
        assert entry["token"] not in output
        for field in ("owner", "purpose", "started_utc", "host"):
            assert entry[field] in output
        assert str(entry["pid"]) in output
    assert "cyan" in output and "left" in output
    if json_flag:
        assert len(json.loads(output)["held"]) == 2


def test_status_pid_alive(monkeypatch):
    lock.take(["cyan"], purpose="local")
    assert lock.status()["held"][0]["pid_alive"] is True
    monkeypatch.setattr(lock.os, "kill", Mock(side_effect=ProcessLookupError))
    assert lock.status()["held"][0]["pid_alive"] is False
    with lock.update() as data:
        data["held"][0]["host"] = "fictional-other-host"
    lock.os.kill.reset_mock()
    assert "pid_alive" not in lock.status()["held"][0]
    lock.os.kill.assert_not_called()


def test_status_on_garbage_file(capsys):
    lock.directory().mkdir()
    (lock.directory() / "bench.lock").write_text("garbage", encoding="utf-8")
    assert lock.main(["status"]) == 3
    assert str(lock.directory() / "bench.lock") in capsys.readouterr().err


@pytest.mark.parametrize("code", [0, 7])
def test_run_releases_on_exit_code(code):
    command = [
        sys.executable,
        "-c",
        f"import os,sys; assert len(os.environ['BENCH_LOCK_TOKEN']) == 16; sys.exit({code})",
    ]
    assert lock.main(["run", "--purpose", "child", "cyan", "--", *command]) == code
    assert not lock.read()["held"] and CYAN in lock.read()["left"]


def test_run_releases_on_exception():
    with pytest.raises(FileNotFoundError):
        lock.run(
            ["cyan"],
            ["/no-such-bench-command"],
            owner="espcars/test",
            purpose="exception",
        )
    assert not lock.read()["held"]


def start_sleep(tmp_path):
    ready = tmp_path / "child.pid"
    script = f"import os; from pathlib import Path; Path({str(ready)!r}).write_text(str(os.getpid())); os.execl('/bin/sleep','sleep','30')"
    process = subprocess.Popen(
        [
            sys.executable,
            str(SCRIPTS / "bench_lock.py"),
            "run",
            "--purpose",
            "signal test",
            "cyan",
            "--",
            sys.executable,
            "-c",
            script,
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    deadline = time.monotonic() + 10
    while not ready.exists() and process.poll() is None and time.monotonic() < deadline:
        time.sleep(0.01)
    assert ready.exists()
    return process, int(ready.read_text(encoding="utf-8"))


@pytest.mark.parametrize(
    "signum,code",
    [
        (signal.SIGINT, 130),
        (signal.SIGTERM, 143),
        (signal.SIGHUP, 129),
        (signal.SIGQUIT, 131),
    ],
)
def test_run_releases_on_sigint(tmp_path, signum, code):
    process, child = start_sleep(tmp_path)
    try:
        process.send_signal(signum)
        process.communicate(timeout=10)
        assert process.returncode == code
        assert not lock.read()["held"]
        with pytest.raises(ProcessLookupError):
            os.kill(child, 0)  # Wrapper waited for its child before releasing.
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()


def test_sigkill_leaves_entry(tmp_path):
    process, child = start_sleep(tmp_path)
    try:
        process.kill()
        process.wait(timeout=10)
        [entry] = lock.read()["held"]
        assert entry["pid"] == process.pid
    finally:
        os.kill(child, signal.SIGTERM)
        process.communicate(timeout=10)


def test_run_refuses_nested(held, monkeypatch):
    held("cyan")
    with pytest.raises(lock.LockError, match="nested"):
        lock.run(["yellow"], ["false"], owner="espcars/test", purpose="nested")
    assert len(lock.read()["held"]) == 1
    monkeypatch.setenv(lock.TOKEN_ENV, "")
    with pytest.raises(lock.LockError, match="nested"):
        lock.run(["yellow"], ["false"], owner="espcars/test", purpose="empty token")
    assert len(lock.read()["held"]) == 1


@pytest.mark.parametrize(
    "board",
    [
        "white",
        "timing-c5",
        "timing-c6",
        "foreign-green",
        "DC:54:75:E1:B2:8C",
        "02:00:00:00:00:01",
    ],
)
def test_run_refuses_non_rig_board(board):
    assert lock.main(["run", "--purpose", "foreign", board, "--", "false"]) == 3
    assert not lock.read()["held"]


def test_take_prints_export_line(capsys, monkeypatch):
    assert lock.main(["take", "--purpose", "manual", "cyan"]) == 0
    output = capsys.readouterr().out
    assert re.fullmatch(r"export BENCH_LOCK_TOKEN=[0-9a-f]{16}\n", output)
    monkeypatch.setenv(lock.TOKEN_ENV, output.strip().split("=", 1)[1])
    assert lock.main(["release"]) == 0


def test_manual_take_records_live_session_leader_and_requires_tty_to_break(
    monkeypatch, capsys
):
    session_leader = os.getpid() + 1
    getsid = Mock(return_value=session_leader)
    monkeypatch.setattr(lock.os, "getsid", getsid)
    kill = Mock()
    monkeypatch.setattr(lock.os, "kill", kill)
    monkeypatch.setattr(lock.os, "isatty", lambda fd: False)

    assert lock.main(["take", "--purpose", "manual", "cyan"]) == 0
    [entry] = lock.read()["held"]
    getsid.assert_called_once_with(0)
    assert entry["pid"] == session_leader
    path = lock.directory() / "bench.lock"
    before = path.read_bytes()

    assert lock.main(["break", "--board", "cyan", "--reason", "operator decision"]) == 3
    assert "is alive, so only a person may break it." in capsys.readouterr().err
    kill.assert_called_once_with(session_leader, 0)
    assert path.read_bytes() == before


def test_manual_take_falls_back_to_parent_when_it_leads_the_session(monkeypatch):
    parent = os.getpid() + 1
    monkeypatch.setattr(lock.os, "getsid", lambda _pid: os.getpid())
    monkeypatch.setattr(lock.os, "getppid", lambda: parent)

    assert lock.main(["take", "--purpose", "manual", "cyan"]) == 0
    [entry] = lock.read()["held"]
    assert entry["pid"] == parent


@pytest.mark.parametrize("kill_error", [None, PermissionError])
def test_manual_take_accepts_live_explicit_pid(monkeypatch, kill_error):
    kill = Mock(side_effect=kill_error)
    monkeypatch.setattr(lock.os, "kill", kill)

    assert lock.main(["take", "--pid", "00123", "--purpose", "manual", "cyan"]) == 0
    [entry] = lock.read()["held"]
    assert entry["pid"] == 123
    kill.assert_called_once_with(123, 0)


@pytest.mark.parametrize(
    ("value", "display"),
    [("123", "123"), ("1\n2", "1 2"), ("１２３", "１２３"), ("0", "0")],
)
def test_manual_take_refuses_invalid_or_dead_explicit_pid(
    monkeypatch, capsys, value, display
):
    monkeypatch.setattr(lock.socket, "gethostname", lambda: "local")
    kill = Mock(side_effect=ProcessLookupError)
    monkeypatch.setattr(lock.os, "kill", kill)
    write(example())
    path = lock.directory() / "bench.lock"
    before = path.read_bytes()
    mutex = Mock()
    monkeypatch.setattr(lock, "_mutex", mutex)

    assert lock.main(["take", "--pid", value, "--purpose", "manual", "cyan"]) == 3

    output = capsys.readouterr()
    assert output.out == ""
    assert output.err == (
        f"bench lock: --pid {display} is not a live process on local; "
        "nothing taken. Pass the pid of the process that keeps the token.\n"
    )
    assert path.read_bytes() == before
    mutex.assert_not_called()
    if value == "123":
        kill.assert_called_once_with(123, 0)
    else:
        kill.assert_not_called()


@pytest.mark.parametrize(
    "owner,code", [("espcars/test", 0), ("esp_timing/test", 3), ("espcars", 3)]
)
def test_owner_prefix(owner, code):
    assert lock.main(["take", "--owner", owner, "--purpose", "owner", "cyan"]) == code


def test_override_is_announced(capsys, held):
    held("cyan")
    assert f"bench lock: TEST override {lock.directory()}" in capsys.readouterr().err
    lock.require_held("cyan")
    assert f"bench lock: TEST override {lock.directory()}" in capsys.readouterr().err


def test_no_test_touches_real_lock(tmp_path, monkeypatch, held):
    monkeypatch.setenv("HOME", str(tmp_path / "home"))
    assert os.environ[lock.OVERRIDE]
    held("cyan")
    lock.require_held("cyan")
    lock.release()
    assert not (Path.home() / ".local/state/kipp-bench").exists()


@pytest.mark.parametrize("reply", ["cyan", EOFError()])
def test_break_refuses_wrong_mac_or_eof(monkeypatch, capsys, reply):
    lock.take(["cyan"], purpose="confirm")
    monkeypatch.setattr(lock.os, "kill", Mock())
    before = (lock.directory() / "bench.lock").read_bytes()
    monkeypatch.setattr(lock.os, "isatty", lambda fd: fd == 0)
    monkeypatch.setattr(
        "builtins.input",
        Mock(side_effect=reply)
        if isinstance(reply, EOFError)
        else Mock(return_value=reply),
    )
    assert (
        lock.main(["break", "--board", "cyan", "--reason", "operator stopped session"])
        == 3
    )
    output = capsys.readouterr()
    assert output.out == ""
    assert output.err.endswith(
        f"{CYAN}: not broken: the typed text did not match {CYAN}.\n"
    )
    assert (lock.directory() / "bench.lock").read_bytes() == before


def test_human_break_can_recover_foreign_entry(monkeypatch):
    monkeypatch.setattr(lock.socket, "gethostname", lambda: "local")
    write(example())
    monkeypatch.setattr(lock.os, "isatty", lambda fd: fd == 0)
    monkeypatch.setattr("builtins.input", lambda: "DC:54:75:E1:B2:8C")
    lock.break_board("white", "human recovery")
    assert lock.read()["held"] == [example()["held"][0]]
    for mac in example()["held"][1]["boards"]:
        assert lock.read()["left"][mac]["image"] == "unknown"


def test_run_releases_when_interrupted_during_take(tmp_path):
    # Interrupt after the atomic take, before it returns to the wrapper. The
    # wrapper must already own the signal handlers in this acquisition window,
    # and must not start CMD once a signal has arrived.
    marker = tmp_path / "popen-called"
    script = f"""
import os, signal, sys
from pathlib import Path
sys.path.insert(0, {str(SCRIPTS)!r})
import bench_lock
original_take = bench_lock.take
original_popen = bench_lock.subprocess.Popen

def marking_popen(*args, **kwargs):
    Path({str(marker)!r}).write_text("started", encoding="utf-8")
    return original_popen(*args, **kwargs)

bench_lock.subprocess.Popen = marking_popen

def interrupted_take(*args, **kwargs):
    token = original_take(*args, **kwargs)
    os.kill(os.getpid(), signal.SIGINT)
    return token

bench_lock.take = interrupted_take
sys.exit(bench_lock.run(["cyan"], ["/bin/sleep", "30"], owner="espcars/test", purpose="acquisition interrupt"))
"""
    result = subprocess.run(
        [sys.executable, "-c", script],
        capture_output=True,
        text=True,
        timeout=10,
        check=False,
    )
    assert result.returncode == 130
    assert not lock.read()["held"]
    assert not marker.exists()
