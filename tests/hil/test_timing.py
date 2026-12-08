"""Host-only tests for script/hil/timing.py (M2, #119): TIM-1..TIM-20.

No board, no real lock: a fake esp_timing git repo in tmp_path that only mimics
the `profile` CLI contract, the conftest temp lock dir, and a fixed fake USB
inventory. Each test names the TIM requirement it pins.
"""

import json
import os
from pathlib import Path
import re
import shlex
import signal
import subprocess
import sys
import time

import pytest

SCRIPTS = Path(__file__).resolve().parents[2] / "script/hil"
sys.path.insert(0, str(SCRIPTS))
lock = __import__("bench_lock")
ports = __import__("ports")
timing = __import__("timing")

CYAN = "A0:F2:62:45:E0:C0"
YELLOW = "14:C1:9F:8B:24:FC"
PURPLE = "94:B9:7E:E4:80:C0"
WHITE = "DC:54:75:E1:B2:8C"
FOREIGN_TOKEN = "0123456789abcdef"
PURPLE_PORT = "/dev/cu.usbserial-0001"

FAKE = r"""
import json, os, sys, time
from pathlib import Path

state = Path(os.environ["FAKE_ET_STATE"])
calls = state / "calls.jsonl"
index = len(calls.read_text(encoding="utf-8").splitlines()) if calls.exists() else 0
plan = json.loads((state / "plan.json").read_text(encoding="utf-8"))
action = plan[index] if index < len(plan) else {}
argv = sys.argv[1:]
opt = lambda name: argv[argv.index(name) + 1] if name in argv else None
with calls.open("a", encoding="utf-8") as stream:
    stream.write(json.dumps({"argv": sys.argv, "cwd": os.getcwd(), "pid": os.getpid(),
                             "token": bool(os.environ.get("BENCH_LOCK_TOKEN")),
                             "kipp": os.environ.get("KIPP_BENCH_LOCK_DIR")}) + "\n")
yaml = Path(argv[1])
overlay = yaml.with_name(yaml.stem + (".untraced.yaml" if "--untraced" in argv else ".profile.yaml"))
overlay.write_text("# overlay\n", encoding="utf-8")
storage = yaml.parent / ".esphome/storage"
storage.mkdir(parents=True, exist_ok=True)
(storage / (overlay.name + ".json")).write_text(json.dumps({"name": "fake-node"}), encoding="utf-8")
build = yaml.parent / ".esphome/build/fake-node/.pioenvs/fake-node"
build.mkdir(parents=True, exist_ok=True)
(build / "firmware.factory.bin").write_bytes(b"image %d" % index)
if action.get("edit_yaml"):
    yaml.write_text(yaml.read_text(encoding="utf-8") + "# edited\n", encoding="utf-8")
out = Path(opt("--out"))
out.mkdir(parents=True)
(out / "capture.json").write_text(json.dumps({"board": opt("--board")}), encoding="utf-8")
print("fake progress %d" % index, file=sys.stderr, flush=True)
if action.get("ready"):
    Path(action["ready"]).write_text(str(os.getpid()), encoding="utf-8")
time.sleep(action.get("sleep", 0))
print(json.dumps({"fake": True, "step": index}))
sys.exit(action.get("exit", 0))
"""

WRAPPER = r"""
import json, sys
config = json.loads(open(sys.argv[1], encoding="utf-8").read())
sys.path.insert(0, config["scripts"])
import ports, timing
ports.enumerate_boards = lambda: config["boards"]
timing.ESP_TIMING_MIN_COMMIT = config["pin"]
timing.self_command = lambda argv: [sys.executable, __file__, sys.argv[1], *argv]
sys.exit(timing.main(sys.argv[2:]))
"""


def usb(name, port, mac, **extra):
    board = {
        "name": name,
        "port": port,
        "mac": mac,
        "location": "1-2.1",
        "vid_pid": "0x303a:0x1001",
        "product": "",
        "usb_serial": mac,
        "foreign": False,
    }
    board.update(extra)
    return board


def purple(port=PURPLE_PORT):
    return usb(
        "purple",
        port,
        "",
        location=ports.REAR_HUB + "2",
        vid_pid="0x10c4:0xea60",
        usb_serial="0001",
    )


RIG = [
    usb("cyan", "/dev/cu.usbmodem-cyan", CYAN),
    usb("yellow", "/dev/cu.usbmodem-yellow", YELLOW),
    purple(),
    usb("white", "/dev/cu.usbmodem-white", WHITE),
    usb("timing-c5", "/dev/cu.usbmodem-tc5", "14:C1:9F:8B:24:DC"),
    usb("foreign-green", "/dev/cu.usbmodem-green", "F0:F5:BD:0E:DD:50", foreign=True),
]


def git(root, *args):
    return subprocess.run(
        [
            "git",
            "-c",
            "user.name=test",
            "-c",
            "user.email=test@example.invalid",
            "-c",
            "commit.gpgsign=false",
            "-c",
            "core.hooksPath=/dev/null",
            "-C",
            str(root),
            *args,
        ],
        check=True,
        capture_output=True,
        text=True,
    ).stdout.strip()


def make_et(root, *, script=True, venv=True):
    """A fake esp_timing checkout: commit 1 = the pin, commit 2 = HEAD."""
    root.mkdir(parents=True)
    git(root, "init", "-q", "-b", "main")
    (root / ".gitignore").write_text(".venv/\n", encoding="utf-8")
    (root / "README").write_text("fake esp_timing\n", encoding="utf-8")
    git(root, "add", "-A")
    git(root, "commit", "-q", "-m", "pin")
    pin = git(root, "rev-parse", "HEAD")
    if script:
        (root / "scripts").mkdir()
        (root / "scripts/esp_timing.py").write_text(FAKE, encoding="utf-8")
    (root / "CHANGES").write_text("after the pin\n", encoding="utf-8")
    git(root, "add", "-A")
    git(root, "commit", "-q", "-m", "head")
    if venv:
        (root / ".venv/bin").mkdir(parents=True)
        (root / ".venv/bin/python").symlink_to(sys.executable)
    return root.resolve(), pin, git(root, "rev-parse", "HEAD")


class Bench:
    """One test's world: fake esp_timing, a config repo with the YAML, a plan, the inventory."""

    def __init__(self, tmp_path, monkeypatch):
        self.tmp = tmp_path
        self.monkeypatch = monkeypatch
        self.et, self.pin, self.head = make_et(tmp_path / "esp-timing")
        monkeypatch.setattr(timing, "ESP_TIMING_MIN_COMMIT", self.pin)
        monkeypatch.setenv("ESP_TIMING_DIR", str(self.et))
        monkeypatch.delenv("KIPP_BENCH_LOCK_DIR", raising=False)
        self.state = tmp_path / "fake-state"
        self.state.mkdir()
        monkeypatch.setenv("FAKE_ET_STATE", str(self.state))
        self.plan([])
        self.cfg = tmp_path / "cfg"
        self.cfg.mkdir()
        git(self.cfg, "init", "-q", "-b", "main")
        (self.cfg / ".gitignore").write_text(".esphome/\n", encoding="utf-8")
        self.yaml = self.cfg / "ring.yaml"
        self.yaml.write_text("esphome:\n  name: fake-node\n", encoding="utf-8")
        git(self.cfg, "add", "-A")
        git(self.cfg, "commit", "-q", "-m", "cfg")
        self.out = tmp_path / "run"
        self.boards(RIG)

    def boards(self, inventory):
        self.inventory = inventory
        self.monkeypatch.setattr(ports, "enumerate_boards", lambda: self.inventory)

    def plan(self, steps):
        (self.state / "plan.json").write_text(json.dumps(steps), encoding="utf-8")

    def args(self, board="cyan", *extra, out=True):
        argv = [board, str(self.yaml), "--component", "can_gateway", "--ladder"]
        return argv + (["--out", str(self.out)] if out else []) + list(extra)

    def calls(self):
        path = self.state / "calls.jsonl"
        if not path.exists():
            return []
        return [
            json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()
        ]

    def index(self):
        return json.loads((self.out / "timing-run.json").read_text(encoding="utf-8"))

    def wrapper(self, *argv):
        config = self.tmp / "wrapper.json"
        config.write_text(
            json.dumps(
                {"scripts": str(SCRIPTS), "boards": self.inventory, "pin": self.pin}
            ),
            encoding="utf-8",
        )
        script = self.tmp / "wrapper.py"
        script.write_text(WRAPPER, encoding="utf-8")
        return [sys.executable, str(script), str(config), *argv]

    def own_lock_via_wrapper(self):
        # The re-run under bench_lock.run is a fresh process: it needs the fake inventory too.
        prefix = self.wrapper()
        self.monkeypatch.setattr(timing, "self_command", lambda argv: [*prefix, *argv])


@pytest.fixture
def bench(tmp_path, monkeypatch):
    return Bench(tmp_path, monkeypatch)


@pytest.fixture(autouse=True)
def no_esptool(monkeypatch):
    """TIM-6: no esptool spawn and no mutation_board from timing.py."""

    class Guard(subprocess.Popen):
        def __init__(self, args, *rest, **kwargs):
            assert "esptool" not in " ".join(map(str, args)), args
            super().__init__(args, *rest, **kwargs)

    monkeypatch.setattr(subprocess, "Popen", Guard)
    monkeypatch.setattr(
        ports, "mutation_board", lambda *_a, **_k: pytest.fail("mutation_board called")
    )


@pytest.fixture(autouse=True)
def no_real_rerun(monkeypatch):
    """The own-lock re-run must use the fake inventory: tests opt in via own_lock_via_wrapper."""
    monkeypatch.setattr(
        timing, "self_command", lambda _argv: pytest.fail("unfaked re-run")
    )


@pytest.fixture
def must_refuse(monkeypatch):
    """A refusal test fails, with no side effect, if timing.py gets past its checks."""
    monkeypatch.setattr(
        timing, "ladder_in_session", lambda *_a: pytest.fail("ran a ladder")
    )
    monkeypatch.setattr(lock, "run", lambda *_a, **_k: pytest.fail("took the lock"))


def lock_bytes():
    path = lock.directory() / "bench.lock"
    return path.read_bytes() if path.exists() else None


def seed_foreign(boards=(WHITE,), owner="esp_timing/x", token=FOREIGN_TOKEN):
    data = lock.read()
    data["held"].append(
        {
            "token": token,
            "owner": owner,
            "purpose": "foreign session",
            "started_utc": "2026-12-08T10:00:00+00:00",
            "boards": sorted(boards),
            "host": "elsewhere",
            "pid": 4242,
        }
    )
    lock.directory().mkdir(parents=True, exist_ok=True)
    (lock.directory() / "bench.lock").write_text(
        json.dumps(data, indent=2), encoding="utf-8"
    )


def entry_of(owner):
    return next(e for e in lock.read()["held"] if e["owner"] == owner)


def wait_for(path, process, seconds=20):
    deadline = time.monotonic() + seconds
    while not path.exists() and process.poll() is None and time.monotonic() < deadline:
        time.sleep(0.02)
    assert path.exists(), process.communicate(timeout=5)


def snapshot(root):
    state = {}
    for path in sorted(root.rglob("*")):
        info = path.lstat()
        content = (
            path.read_bytes() if path.is_file() and not path.is_symlink() else None
        )
        state[path.relative_to(root).as_posix()] = (
            info.st_mtime_ns,
            info.st_size,
            content,
        )
    return state


HEX40 = re.compile(r"[0-9a-f]{40}")


def check_index(doc, *, finished=True):
    """TIM-18: the section-5 shape of timing-run.json."""
    assert set(doc) == {
        "schema",
        "started_utc",
        "finished_utc",
        "argv",
        "board",
        "yaml",
        "components",
        "seconds",
        "espcars",
        "esp_timing",
        "lock",
        "steps",
        "exit_code",
        "exit_reason",
    }
    assert doc["schema"] == "espcars-timing-run/1"
    assert isinstance(doc["started_utc"], str)
    assert (doc["finished_utc"] is not None) == finished
    assert (doc["exit_code"] is not None) == finished
    assert all(isinstance(a, str) for a in doc["argv"])
    assert set(doc["board"]) == {"name", "mac", "transport"}
    assert doc["board"]["transport"] in {"native_usb", "uart_bridge"}
    assert set(doc["yaml"]) == {"path", "sha256_before", "sha256_after"}
    assert re.fullmatch(r"[0-9a-f]{64}", doc["yaml"]["sha256_before"])
    assert HEX40.fullmatch(doc["espcars"]["commit"])
    assert isinstance(doc["espcars"]["dirty"], bool)
    assert "esphome_version" in doc["espcars"]
    et = doc["esp_timing"]
    assert HEX40.fullmatch(et["commit"]) and HEX40.fullmatch(et["min_commit"])
    assert et["dirty"] is False
    # esp_timing shlex-splits --esphome and runs it without a shell: no `$VAR` may reach it.
    esphome = shlex.split(et["esphome"])
    assert esphome[0] == "sh" and esphome[1].endswith("/scripts/esphome.sh")
    assert Path(esphome[1]).is_absolute() and "$" not in et["esphome"]
    assert "esphome_version" in et
    assert doc["lock"]["mode"] in {"caller", "own"} and doc["lock"]["owner"].startswith(
        "espcars/"
    )
    for step in doc["steps"]:
        assert set(step) == {
            "id",
            "argv",
            "started_utc",
            "port",
            "status",
            "esp_timing_exit",
            "exit_reason",
            "image",
            "factory_sha256",
        }
        assert step["id"] in timing.STEPS and step["status"] in {
            "done",
            "failed",
            "skipped",
        }
    assert [s["id"] for s in doc["steps"]] == list(timing.STEPS[: len(doc["steps"])])
    if finished:
        assert len(doc["steps"]) == 3


# --- TIM-1: ESP_TIMING_DIR only ----------------------------------------------------


@pytest.mark.parametrize("case", ["unset", "not-git", "subdir", "no-venv", "no-script"])
def test_tim1_esp_timing_dir_refusals(
    case, bench, must_refuse, tmp_path, monkeypatch, capsys
):
    monkeypatch.setattr(ports, "enumerate_boards", lambda: pytest.fail("USB touched"))
    if case == "unset":
        monkeypatch.delenv("ESP_TIMING_DIR")
    elif case == "not-git":
        (tmp_path / "plain").mkdir()
        monkeypatch.setenv("ESP_TIMING_DIR", str(tmp_path / "plain"))
    elif case == "subdir":
        monkeypatch.setenv("ESP_TIMING_DIR", str(bench.et / "scripts"))
    else:
        root, pin, _ = make_et(
            tmp_path / case, venv=case != "no-venv", script=case != "no-script"
        )
        monkeypatch.setattr(timing, "ESP_TIMING_MIN_COMMIT", pin)
        monkeypatch.setenv("ESP_TIMING_DIR", str(root))
    assert timing.main(bench.args()) == 2
    assert "ESP_TIMING_DIR" in capsys.readouterr().err
    assert lock_bytes() is None and not bench.calls() and not bench.out.exists()


def test_tim1_no_default_esp_timing_path():
    text = (SCRIPTS / "timing.py").read_text(encoding="utf-8")
    assert not re.search(r"(~|/Users/|/home/|repos/)[^\s\"']*esp_timing", text)
    assert "dev/repos" not in text


# --- TIM-2 / TIM-3: pin ancestry, clean tree -------------------------------------------


def test_tim2_pin_ancestor_passes(bench):
    assert timing.main(bench.args("cyan", "--dry-run")) == 0


@pytest.mark.parametrize("pin", ["side", "unknown"])
def test_tim2_pin_not_ancestor_refused(pin, bench, must_refuse, monkeypatch, capsys):
    if pin == "side":
        tree = git(bench.et, "rev-parse", f"{bench.pin}^{{tree}}")
        value = git(bench.et, "commit-tree", tree, "-p", bench.pin, "-m", "side")
    else:
        value = "f" * 40
    monkeypatch.setattr(timing, "ESP_TIMING_MIN_COMMIT", value)
    assert timing.main(bench.args("cyan", "--dry-run")) == 2
    assert "does not descend" in capsys.readouterr().err


@pytest.mark.parametrize("change", ["modified", "untracked"])
def test_tim3_dirty_tree_refused(change, bench, must_refuse, capsys):
    if change == "modified":
        (bench.et / "README").write_text("edited\n", encoding="utf-8")
    else:
        (bench.et / "notes.txt").write_text("new\n", encoding="utf-8")
    assert timing.main(bench.args()) == 2
    assert "dirty" in capsys.readouterr().err
    assert not bench.calls() and lock_bytes() is None


def test_tim3_ignored_file_passes(bench):
    (bench.et / ".venv/cache.txt").write_text("ignored\n", encoding="utf-8")
    assert timing.main(bench.args("cyan", "--dry-run")) == 0


# --- TIM-4: never write inside ESP_TIMING_DIR -------------------------------------------


def test_tim4_esp_timing_tree_untouched(bench, held):
    held("cyan")
    # A stat-dirty but content-clean file: a plain `git status` would rewrite .git/index.
    os.utime(bench.et / "README", (1_000_000_000, 1_000_000_000))
    before = snapshot(bench.et)
    assert ".git/index" in before
    assert timing.main(bench.args()) == 0
    assert snapshot(bench.et) == before
    assert len(bench.calls()) == 3


def test_tim4_only_read_only_git_calls(bench, held, monkeypatch):
    held("cyan")
    seen = []
    real = timing.git

    def spy(root, *args):
        if Path(root) == bench.et:
            seen.append(args[0] if args[0] != "merge-base" else " ".join(args[:2]))
        return real(root, *args)

    monkeypatch.setattr(timing, "git", spy)
    assert timing.main(bench.args()) == 0
    assert set(seen) == {"rev-parse", "merge-base --is-ancestor", "status"}


# --- TIM-5 / TIM-6 / TIM-7: board identity -----------------------------------------------


@pytest.mark.parametrize(
    "board,inventory",
    [
        ("white", RIG),
        ("timing-c5", RIG),
        ("14:C1:9F:8B:24:DC", RIG),
        ("F0:F5:BD:0E:DD:50", RIG),
        ("yellow", [b for b in RIG if b["name"] != "yellow"]),
        ("purple", [*RIG, purple("/dev/cu.usbserial-0002")]),
        ("02:00:00:00:00:01", RIG),
    ],
)
def test_tim5_identity_refusals(board, inventory, bench, must_refuse, capsys):
    bench.boards(inventory)
    with pytest.raises(ValueError) as expected:
        ports.resolve_board(board, inventory)
    assert timing.main(bench.args(board)) == 1
    assert str(expected.value) in capsys.readouterr().err
    assert lock_bytes() is None and not bench.calls()


@pytest.mark.parametrize("board", ["cyan", CYAN, CYAN.lower()])
def test_tim5_board_mac_passed(board, bench, capsys):
    assert timing.main(bench.args(board, "--dry-run")) == 0
    out = capsys.readouterr().out
    assert out.count(f"--board {CYAN}") == 3
    assert "--usb-serial" not in out and "--port" not in out


def test_tim6_purple_port_no_esptool(bench, held):
    held("purple")
    assert timing.main(bench.args("purple")) == 0
    for call in bench.calls():
        argv = call["argv"]
        assert argv[argv.index("--board") + 1] == PURPLE
        assert argv[argv.index("--port") + 1] == PURPLE_PORT
    assert bench.index()["board"]["transport"] == "uart_bridge"


def test_tim6_native_usb_has_no_port(bench, held):
    held("cyan")
    assert timing.main(bench.args()) == 0
    assert all("--port" not in call["argv"] for call in bench.calls())
    assert bench.index()["board"]["transport"] == "native_usb"


def test_tim7_resolves_before_each_step(bench, held, monkeypatch):
    held("purple")
    ports_seen = iter(f"/dev/cu.usbserial-{n}" for n in range(10))
    real = ports.resolve_board
    count = []

    def renumbering(want, boards=None):
        count.append(want)
        bench.inventory = [b for b in RIG if b["name"] != "purple"] + [
            purple(next(ports_seen))
        ]
        return real(want, boards)

    monkeypatch.setattr(ports, "resolve_board", renumbering)
    assert timing.main(bench.args("purple")) == 0
    assert len(count) == 1 + 3  # preflight, then once per step
    used = [c["argv"][c["argv"].index("--port") + 1] for c in bench.calls()]
    assert used == ["/dev/cu.usbserial-1", "/dev/cu.usbserial-2", "/dev/cu.usbserial-3"]


# --- TIM-8 / TIM-9 / TIM-10: the lock ----------------------------------------------------


def test_tim8_caller_token_holding_board_runs(bench, held):
    held("cyan")
    assert timing.main(bench.args()) == 0
    assert all(call["token"] for call in bench.calls())
    assert bench.index()["lock"] == {
        "mode": "caller",
        "owner": "espcars/bench",
        "purpose": "host test",
    }


@pytest.mark.parametrize("case", ["holds-other", "foreign-owner", "stale", "empty"])
def test_tim8_caller_token_refusals(case, bench, held, monkeypatch, capsys):
    if case == "holds-other":
        held("yellow")
    elif case == "foreign-owner":
        seed_foreign(boards=(CYAN,))
        monkeypatch.setenv(lock.TOKEN_ENV, FOREIGN_TOKEN)
    elif case == "stale":
        seed_foreign()
        monkeypatch.setenv(lock.TOKEN_ENV, "feedfacefeedface")
    else:
        monkeypatch.setenv(lock.TOKEN_ENV, "")
    before = lock_bytes()
    assert timing.main(bench.args()) == 3
    assert "bench lock:" in capsys.readouterr().err
    assert lock_bytes() == before and not bench.calls() and not bench.out.exists()


def test_tim9_own_lock_takes_and_releases(bench):
    bench.own_lock_via_wrapper()
    assert timing.main(bench.args()) == 0
    data = lock.read()
    assert data["held"] == []
    assert data["left"][CYAN]["owner"] == "espcars/timing"
    assert data["left"][CYAN]["image"].startswith("esp_timing:3-lean:")
    index = bench.index()
    assert index["lock"]["mode"] == "own" and index["lock"]["owner"] == "espcars/timing"
    assert index["lock"]["purpose"] == "timing.py ladder can_gateway ring on cyan"


def test_tim9_held_board_refused(bench, capsys):
    bench.own_lock_via_wrapper()
    seed_foreign(boards=(CYAN,))
    before = lock_bytes()
    assert timing.main(bench.args()) == 3
    assert "held by esp_timing/x" in capsys.readouterr().err
    assert lock_bytes() == before and not bench.calls() and not bench.out.exists()


def test_tim9_sigint_releases(bench):
    ready = bench.tmp / "ready"
    bench.plan([{"ready": str(ready), "sleep": 60}])
    process = subprocess.Popen(
        bench.wrapper(*bench.args()), stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    try:
        wait_for(ready, process)
        assert entry_of("espcars/timing")["boards"] == [CYAN]
        process.send_signal(signal.SIGINT)
        process.communicate(timeout=30)
        assert process.returncode == 130
        data = lock.read()
        assert not [e for e in data["held"] if e["owner"] == "espcars/timing"]
        assert data["left"][CYAN]["image"] == "unknown"
        with pytest.raises(ProcessLookupError):
            os.kill(int(ready.read_text(encoding="utf-8")), 0)
        index = bench.index()
        assert index["exit_code"] == 130
        assert [s["status"] for s in index["steps"]] == ["failed", "skipped", "skipped"]
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()


@pytest.mark.parametrize("mode", ["own", "caller"])
def test_tim10_foreign_entry_untouched(mode, bench, held):
    seed_foreign()
    foreign = json.dumps(entry_of("esp_timing/x"), sort_keys=True)
    if mode == "own":
        bench.own_lock_via_wrapper()
    else:
        held("cyan")
    assert timing.main(bench.args()) == 0
    assert json.dumps(entry_of("esp_timing/x"), sort_keys=True) == foreign
    assert WHITE not in lock.read()["left"]


# --- TIM-11 / TIM-12: flash evidence, one lock dir ---------------------------------------


@pytest.mark.parametrize(
    "codes,image",
    [
        ((0, 0, 0), "esp_timing:3-lean:"),
        ((0, 0, 3), "esp_timing:3-lean:"),
        ((0, 0, 2), "unknown"),
    ],
)
def test_tim11_flash_record(codes, image, bench, held):
    held("cyan")
    bench.plan([{"exit": c} for c in codes])
    timing.main(bench.args())
    record = lock.require_held("cyan")[CYAN]
    assert record["image"].startswith(image)
    if image != "unknown":
        assert record["image"] == f"esp_timing:3-lean:ring.yaml @{bench.head[:12]}"
        assert re.fullmatch(r"[0-9a-f]{64}", record["sha256"])
        assert re.fullmatch(r"[0-9a-f]{12}(\+dirty)?", record["commit"])
        assert bench.index()["steps"][2]["factory_sha256"] == record["sha256"]
    else:
        assert record["sha256"] is None


def test_tim11_unknown_before_each_step(bench, held, monkeypatch):
    held("cyan")
    images = []
    real = lock.record_flash

    def spy(board, **kwargs):
        images.append(kwargs.get("image", "unknown"))
        return real(board, **kwargs)

    monkeypatch.setattr(lock, "record_flash", spy)
    assert timing.main(bench.args()) == 0
    assert [i.split(" @")[0] for i in images] == [
        "unknown",
        "esp_timing:1-untraced:ring.yaml",
        "unknown",
        "esp_timing:2-aggregate:ring.yaml",
        "unknown",
        "esp_timing:3-lean:ring.yaml",
    ]


def test_tim11_image_label_is_repo_relative():
    assert (
        timing.yaml_label(timing.REPO / "tests/hil/ring-cyan.yaml")
        == "tests/hil/ring-cyan.yaml"
    )
    assert timing.yaml_label(Path("/elsewhere/ring.yaml")) is None


def test_tim12_child_gets_same_lock_dir(bench, held):
    held("cyan")
    assert timing.main(bench.args()) == 0
    assert {call["kipp"] for call in bench.calls()} == {str(lock.directory())}


def test_tim12_mismatched_lock_dir_refused(
    bench, must_refuse, held, monkeypatch, tmp_path
):
    held("cyan")
    monkeypatch.setenv("KIPP_BENCH_LOCK_DIR", str(tmp_path / "other-lock"))
    before = lock_bytes()
    assert timing.main(bench.args()) == 3
    assert lock_bytes() == before and not bench.calls()


def test_tim12_matching_lock_dir_accepted(bench, monkeypatch):
    monkeypatch.setenv("KIPP_BENCH_LOCK_DIR", str(lock.directory()))
    assert timing.main(bench.args("cyan", "--dry-run")) == 0


# --- TIM-13 / TIM-14 / TIM-20: the ladder and its exit codes --------------------------------


def test_tim13_argv_table(bench, held, monkeypatch):
    held("cyan")
    interpreters = []
    real = timing.run_child

    def spy(argv, *rest):
        interpreters.append(argv[0])
        return real(argv, *rest)

    monkeypatch.setattr(timing, "run_child", spy)
    assert (
        timing.main(bench.args("cyan", "--component", "isotp", "--seconds", "7")) == 0
    )
    assert interpreters == [str(bench.et / ".venv/bin/python")] * 3
    head = [str(bench.et / "scripts/esp_timing.py"), "profile", str(bench.yaml)]
    out = bench.out.resolve()
    tail = [
        "--board",
        CYAN,
        "--esphome",
        timing.esphome_command(bench.et),
        "--seconds",
        "7",
        "--out",
    ]
    comps = ["--component", "can_gateway", "isotp"]
    assert [call["argv"] for call in bench.calls()] == [
        [*head, "--untraced", *tail, str(out / "1-untraced")],
        [
            *head,
            *comps,
            "--aggregate",
            "--lean",
            "--baseline",
            str(out / "1-untraced"),
            *tail,
            str(out / "2-aggregate"),
        ],
        [*head, *comps, "--lean", *tail, str(out / "3-lean")],
    ]
    assert {call["cwd"] for call in bench.calls()} == {str(bench.et)}
    assert (
        (bench.out / "meta/1-untraced.result.json")
        .read_text(encoding="utf-8")
        .startswith('{"fake": true')
    )
    assert "fake progress 0" in (bench.out / "meta/1-untraced.stderr.log").read_text(
        encoding="utf-8"
    )


@pytest.mark.parametrize(
    "codes,expected,statuses",
    [
        ((0, 0, 0), 0, ["done", "done", "done"]),
        ((3, 0, 0), 4, ["done", "done", "done"]),
        ((0, 2), 2, ["done", "failed", "skipped"]),
        ((3, 1), 1, ["done", "failed", "skipped"]),
        ((1,), 1, ["failed", "skipped", "skipped"]),
        ((0, 3, 2), 2, ["done", "done", "failed"]),
        ((0, 0, 7), 1, ["done", "done", "failed"]),
    ],
)
def test_tim14_tim20_exit_sequences(codes, expected, statuses, bench, held):
    held("cyan")
    bench.plan([{"exit": c} for c in codes])
    assert timing.main(bench.args()) == expected
    index = bench.index()
    assert len(bench.calls()) == len(codes)
    assert [s["status"] for s in index["steps"]] == statuses
    assert index["exit_code"] == expected
    assert (index["exit_reason"] is None) == (expected == 0)
    if expected == 4:
        assert "capture incomplete" in index["exit_reason"]
    stopper = timing.STEPS[len(codes) - 1]
    for step in index["steps"][len(codes) :]:
        assert step["exit_reason"] == f"ladder stopped at {stopper}"


# --- TIM-15 / TIM-16: the YAML and its overlay -----------------------------------------------


def test_tim15_yaml_edit_exits_1(bench, held):
    held("cyan")
    bench.plan([{"edit_yaml": True}])
    assert timing.main(bench.args()) == 1
    index = bench.index()
    assert len(bench.calls()) == 1
    assert index["yaml"]["sha256_before"] != index["yaml"]["sha256_after"]
    assert index["steps"][0]["exit_reason"] == "YAML changed during the step"


def test_tim15_clean_run_equal_hashes_and_no_config_option(bench, held):
    held("cyan")
    assert timing.main(bench.args()) == 0
    index = bench.index()
    assert index["yaml"]["sha256_before"] == index["yaml"]["sha256_after"]
    assert all("-s" not in call["argv"] for call in bench.calls())
    options = {o for action in timing.parser()._actions for o in action.option_strings}
    assert options == {
        "-h",
        "--help",
        "--component",
        "--ladder",
        "--seconds",
        "--out",
        "--dry-run",
        "--own-lock",
    }


@pytest.mark.parametrize("codes", [(0, 0, 0), (0, 2)])
def test_tim16_overlay_moved_out(codes, bench, held):
    held("cyan")
    bench.plan([{"exit": c} for c in codes])
    timing.main(bench.args())
    assert git(bench.cfg, "status", "--porcelain") == ""
    meta = sorted(p.name for p in (bench.out / "meta").glob("*.overlay.yaml"))
    assert meta == [f"{s}.overlay.yaml" for s in timing.STEPS[: len(codes)]]


@pytest.mark.parametrize("kind", ["profile", "untraced"])
def test_tim16_existing_overlay_refused(kind, bench, must_refuse, held):
    held("cyan")
    (bench.cfg / f"ring.{kind}.yaml").write_text("# left over\n", encoding="utf-8")
    before = lock_bytes()
    assert timing.main(bench.args()) == 2
    assert lock_bytes() == before and not bench.calls() and not bench.out.exists()


def test_tim16_gitignore_covers_overlays():
    repo = timing.REPO
    for name in (
        "tests/hil/ring-cyan.profile.yaml",
        "tests/hil/ring-cyan.untraced.yaml",
    ):
        assert (
            subprocess.run(
                ["git", "-C", str(repo), "check-ignore", "-q", name], check=False
            ).returncode
            == 0
        )


# --- TIM-17 / TIM-18 / TIM-19: run dir, index, dry run ---------------------------------------


@pytest.mark.parametrize(
    "case",
    ["relative-in-repo", "symlink-into-repo", "in-esp-timing", "not-empty", "a-file"],
)
def test_tim17_out_dir_refusals(
    case, bench, must_refuse, tmp_path, monkeypatch, capsys
):
    if case == "relative-in-repo":
        monkeypatch.chdir(timing.REPO)
        out = "./x"
    elif case == "symlink-into-repo":
        (tmp_path / "link").symlink_to(timing.REPO)
        out = str(tmp_path / "link/x")
    elif case == "in-esp-timing":
        out = str(bench.et / "x")
    elif case == "not-empty":
        (tmp_path / "full").mkdir()
        (tmp_path / "full/old").write_text("x", encoding="utf-8")
        out = str(tmp_path / "full")
    else:
        (tmp_path / "file").write_text("x", encoding="utf-8")
        out = str(tmp_path / "file")
    assert timing.main([*bench.args(out=False), "--out", out]) == 2
    assert "--out" in capsys.readouterr().err
    assert not (timing.REPO / "x").exists() and not (bench.et / "x").exists()
    assert lock_bytes() is None and not bench.calls()


def test_tim17_new_and_empty_out_pass(bench, tmp_path):
    assert (
        timing.main(
            [*bench.args(out=False), "--out", str(tmp_path / "new"), "--dry-run"]
        )
        == 0
    )
    (tmp_path / "empty").mkdir()
    assert (
        timing.main(
            [*bench.args(out=False), "--out", str(tmp_path / "empty"), "--dry-run"]
        )
        == 0
    )


def test_tim17_default_run_dir(bench, tmp_path, monkeypatch, capsys):
    monkeypatch.setenv("HOME", str(tmp_path / "home"))
    assert timing.main(bench.args("cyan", "--dry-run", out=False)) == 0
    run = capsys.readouterr().out.splitlines()[0].removeprefix("run dir: ")
    base = (tmp_path / "home/.local/state/kipp-bench/timing").resolve()
    assert re.fullmatch(
        re.escape(str(base)) + r"/\d{8}T\d{6}Z-cyan-ring-can_gateway", run
    )
    assert not (tmp_path / "home").exists()


def test_tim18_index_after_full_run(bench, held):
    token = held("cyan")
    assert timing.main(bench.args()) == 0
    index = bench.index()
    check_index(index)
    assert (
        index["esp_timing"]["commit"] == bench.head
        and index["esp_timing"]["min_commit"] == bench.pin
    )
    assert index["espcars"]["commit"] == git(timing.REPO, "rev-parse", "HEAD")
    assert index["board"] == {"name": "cyan", "mac": CYAN, "transport": "native_usb"}
    assert index["yaml"]["path"] == str(bench.yaml)
    text = (bench.out / "timing-run.json").read_text(encoding="utf-8")
    assert token not in text and not re.search(r"\b[0-9a-f]{16}\b", text)


def test_tim18_partial_index_after_kill(bench, held):
    held("cyan")
    ready = bench.tmp / "ready"
    bench.plan([{}, {"ready": str(ready), "sleep": 60}])
    process = subprocess.Popen(
        bench.wrapper(*bench.args()), stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    try:
        wait_for(ready, process)
        process.kill()
        process.wait(timeout=10)
    finally:
        if ready.exists():
            os.kill(int(ready.read_text(encoding="utf-8")), signal.SIGKILL)
    index = bench.index()
    check_index(index, finished=False)
    assert [s["status"] for s in index["steps"]] == ["done", "failed"]
    assert index["steps"][1]["exit_reason"] == "in progress (no result yet)"


def test_tim19_dry_run_touches_nothing(bench, held, capsys):
    held("purple")
    before = lock_bytes()
    assert timing.main(bench.args("purple", "--dry-run")) == 0
    out = capsys.readouterr().out.splitlines()
    assert out[0] == f"run dir: {bench.out.resolve()}"
    assert [line.split(":")[0] for line in out[1:]] == list(timing.STEPS)
    assert all(f"--board {PURPLE} --port {PURPLE_PORT}" in line for line in out[1:])
    assert lock_bytes() == before and not bench.calls() and not bench.out.exists()
    assert git(bench.cfg, "status", "--porcelain") == ""
