#!/usr/bin/env python3
"""Run esp_timing's measurement ladder on one rig board, by MAC, under the lock.

esp_timing has no ladder option. `--ladder` is three separate `profile` runs,
in order, on one board with one YAML and one `--seconds`. Each builds, flashes
and captures its own image:

  1-untraced   --untraced                                  untraced baseline
  2-aggregate  --component C... --aggregate --lean
               --baseline <out>/1-untraced                 observer cost
  3-lean       --component C... --lean                     narrow trace

The deep step needs a function list chosen from step 3: run it by hand.

esp_timing is found only through ESP_TIMING_DIR: a clean checkout at or after
ESP_TIMING_MIN_COMMIT. timing.py never writes there. Results go to a run dir
outside the repo (default ~/.local/state/kipp-bench/timing/<run-id>/); the
overlay esp_timing writes beside the YAML is moved into it after every step.

Lock: with BENCH_LOCK_TOKEN set, the caller's espcars/ entry must hold the
board. Unset, timing.py runs itself again under `bench_lock.run` as
espcars/timing, the one script that takes the lock for itself.

Exit: 0 every step passed; 1 identity refusal, YAML changed, a step exited 1,
internal error; 2 usage, esp_timing checkout, run dir or overlay refusal, a
step exited 2; 3 lock refusal; 4 a step's capture incomplete (esp_timing's 3);
130/128+n interrupted. See tests/hil/HIL.md.

Usage:
    ESP_TIMING_DIR=<clean esp_timing checkout> .venv/bin/python script/hil/timing.py \\
        cyan tests/hil/ring-cyan.yaml --component can_gateway --ladder [--seconds 5] [--out DIR] [--dry-run]
"""

import argparse
from contextlib import suppress
from datetime import UTC, datetime
import hashlib
import importlib.metadata
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import subprocess
import sys
import threading
import time

import bench_lock
from hil_flash import factory_sha256
import ports

REPO = Path(__file__).resolve().parents[2]
ENV_DIR = "ESP_TIMING_DIR"
# esp_timing's `--board` landed here ("select-board-by-mac 4.1/5.1").
ESP_TIMING_MIN_COMMIT = "045522a6613dc08cc172de38e699bd1bf2f00fab"
KIPP_LOCK_DIR = "KIPP_BENCH_LOCK_DIR"
OWNER = "espcars/timing"


def esphome_command(et_root):
    """esp_timing's `--esphome`: it shlex-splits the value and runs it without a shell
    (esp_timing cli/commands.py:749 at 045522a6), so the path is resolved here, never as `$VAR`."""
    return shlex.join(["sh", str(Path(et_root) / "scripts/esphome.sh")])


SCHEMA = "espcars-timing-run/1"
STEPS = ("1-untraced", "2-aggregate", "3-lean")
# The overlay esp_timing writes beside the YAML, per step.
OVERLAY = {"1-untraced": "untraced", "2-aggregate": "profile", "3-lean": "profile"}
SIGNALS = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT)
# Most fundamental first: 1 > 2 > 4 > 0. esp_timing's 3 becomes 4 (3 is the lock).
RANK = {0: 0, 4: 1, 2: 2, 1: 3}
STEP_CODE = {0: 0, 1: 1, 2: 2, 3: 4}


class Refusal(Exception):
    """A refusal before or between steps, with its exit code."""

    def __init__(self, code, message):
        super().__init__(message)
        self.code = code


def now():
    return datetime.now(UTC).isoformat(timespec="seconds")


def git(root, *args):
    # Read-only: never let git refresh the index of a tree it only inspects.
    return subprocess.run(
        ["git", "--no-optional-locks", "-C", str(root), *args],
        capture_output=True,
        text=True,
        check=False,
        env={**os.environ, "GIT_OPTIONAL_LOCKS": "0"},
    )


def esp_timing_checkout():
    """TIM-1..4: the checkout named by ESP_TIMING_DIR, pinned and clean; return (root, HEAD)."""
    raw = os.environ.get(ENV_DIR)
    if not raw:
        raise Refusal(
            2, f"{ENV_DIR} is not set: point it at a clean esp_timing checkout"
        )
    given = Path(raw).expanduser()
    if not given.is_dir():
        raise Refusal(2, f"{ENV_DIR}={raw}: not a directory")
    root = given.resolve()
    top = git(root, "rev-parse", "--show-toplevel")
    if top.returncode or Path(top.stdout.strip()).resolve() != root:
        raise Refusal(2, f"{ENV_DIR}={raw}: not the top level of a git work tree")
    python = root / ".venv/bin/python"
    if not python.is_file() or not os.access(python, os.X_OK):
        raise Refusal(2, f"{ENV_DIR}={raw}: no executable .venv/bin/python")
    if not (root / "scripts/esp_timing.py").is_file():
        raise Refusal(2, f"{ENV_DIR}={raw}: no scripts/esp_timing.py")
    head = git(root, "rev-parse", "HEAD")
    if head.returncode:
        raise Refusal(2, f"{ENV_DIR}={raw}: no HEAD commit")
    pinned = git(root, "merge-base", "--is-ancestor", ESP_TIMING_MIN_COMMIT, "HEAD")
    if pinned.returncode:
        raise Refusal(
            2,
            f"{ENV_DIR}={raw}: HEAD does not descend from {ESP_TIMING_MIN_COMMIT[:12]} (the --board pin)",
        )
    status = git(root, "status", "--porcelain")
    if status.returncode or status.stdout.strip():
        detail = "; ".join(status.stdout.splitlines()[:3]) or status.stderr.strip()
        raise Refusal(
            2, f"{ENV_DIR}={raw}: tree is dirty, measure from a commit ({detail})"
        )
    return root, head.stdout.strip()


def check_lock_dir():
    """TIM-12: esp_timing's children must see the very lock file ESPCars uses."""
    kipp = os.environ.get(KIPP_LOCK_DIR)
    ours = bench_lock.directory().expanduser().resolve()
    if kipp and Path(kipp).expanduser().resolve() != ours:
        raise bench_lock.LockError(
            f"{KIPP_LOCK_DIR}={kipp} is not ESPCars' lock dir {ours}: one shared lock only"
        )


def child_env(et_root):
    env = {**os.environ, ENV_DIR: str(et_root)}
    if os.environ.get(bench_lock.OVERRIDE):
        env[KIPP_LOCK_DIR] = str(bench_lock.directory())
    return env


def resolve(want):
    """TIM-5/6: a rig board through ports.py, passively; Purple keeps his bridge port."""
    try:
        board = ports.resolve_board(want)
    except ValueError as exc:
        raise Refusal(1, str(exc)) from exc
    name = board["name"]
    purple = name == "purple"
    return {
        "name": name,
        "mac": bench_lock.board_id(name),
        "port": board["port"],
        "pass_port": board["port"] if purple else None,
        "transport": "uart_bridge" if purple else "native_usb",
    }


def inside(path, root):
    return path == root or root in path.parents


def run_dir(out, board, yaml, components, et_root):
    """TIM-17: a new or empty dir outside both repos."""
    if out is None:
        stamp = datetime.now(UTC).strftime("%Y%m%dT%H%M%SZ")
        out = (
            Path.home()
            / ".local/state/kipp-bench/timing"
            / f"{stamp}-{board['name']}-{yaml.stem}-{'+'.join(components)}"
        )
    resolved = Path(out).expanduser().resolve()
    for root, label in ((REPO, "the ESPCars repo"), (et_root, ENV_DIR)):
        if inside(resolved, root):
            raise Refusal(
                2,
                f"--out {out}: lies inside {label}; measurements stay outside the repos",
            )
    if resolved.exists() and (not resolved.is_dir() or any(resolved.iterdir())):
        raise Refusal(2, f"--out {out}: exists and is not an empty directory")
    return resolved


def overlay(yaml, kind):
    return yaml.with_name(f"{yaml.stem}.{kind}.yaml")


def check_no_overlay(yaml):
    """TIM-16: an overlay already beside the YAML means a concurrent run or a crash."""
    for kind in ("profile", "untraced"):
        if overlay(yaml, kind).exists():
            raise Refusal(
                2,
                f"{overlay(yaml, kind)}: overlay already present (concurrent run or crash); remove it",
            )


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def yaml_label(yaml):
    """Repo-relative when the YAML lives in ESPCars, else None."""
    with suppress(ValueError):
        return yaml.resolve().relative_to(REPO).as_posix()
    return None


def espcars_commit():
    head = git(REPO, "rev-parse", "HEAD")
    if head.returncode:
        return None, None
    dirty = git(REPO, "diff", "--quiet", "HEAD", "--").returncode
    return head.stdout.strip(), (None if dirty not in (0, 1) else dirty == 1)


def esphome_version(et_root=None):
    """Q5: record both ESPHome versions; esp_timing's is read from its venv metadata, not run."""
    if et_root is None:
        try:
            return importlib.metadata.version("esphome")
        except importlib.metadata.PackageNotFoundError:
            return None
    found = sorted(
        et_root.glob(".venv/lib/python*/site-packages/esphome-*.dist-info/METADATA")
    )
    if len(found) != 1:
        return None
    match = re.search(
        r"^Version: (\S+)$", found[0].read_text(encoding="utf-8"), re.MULTILINE
    )
    return match.group(1) if match else None


def seconds_text(seconds):
    return f"{seconds:g}"


def step_argv(step, ctx, board):
    """TIM-13: the section-3 argv of one step."""
    out = ctx["out"]
    specific = {
        "1-untraced": ["--untraced"],
        "2-aggregate": [
            "--component",
            *ctx["components"],
            "--aggregate",
            "--lean",
            "--baseline",
            str(out / "1-untraced"),
        ],
        "3-lean": ["--component", *ctx["components"], "--lean"],
    }[step]
    port = ["--port", board["pass_port"]] if board["pass_port"] else []
    return [
        str(ctx["et_root"] / ".venv/bin/python"),
        str(ctx["et_root"] / "scripts/esp_timing.py"),
        "profile",
        str(ctx["yaml"]),
        *specific,
        "--board",
        board["mac"],
        *port,
        "--esphome",
        esphome_command(ctx["et_root"]),
        "--seconds",
        seconds_text(ctx["seconds"]),
        "--out",
        str(out / step),
    ]


class Interrupts:
    """Forward SIGINT/TERM/HUP/QUIT to the esp_timing child; stop the ladder after it."""

    def __init__(self):
        self.caught = None
        self.child = None
        self.previous = {}

    def __enter__(self):
        for signum in SIGNALS:
            self.previous[signum] = signal.signal(signum, self.forward)
        return self

    def __exit__(self, *_exc):
        for signum, handler in self.previous.items():
            signal.signal(signum, handler)

    def forward(self, signum, _frame):
        self.caught = signum
        child = self.child
        if child is not None and child.poll() is None:
            with suppress(ProcessLookupError):
                os.killpg(child.pid, signum)

    def code(self):
        return 130 if self.caught == signal.SIGINT else 128 + self.caught


def run_child(argv, ctx, step, interrupts):
    """Stdout is esp_timing's JSON result; stderr streams through and is teed to a log."""
    meta = ctx["out"] / "meta"
    with (meta / f"{step}.stderr.log").open("wb") as log:
        child = subprocess.Popen(
            argv,
            cwd=ctx["et_root"],
            env=ctx["env"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            start_new_session=True,
        )
        interrupts.child = child
        try:
            if interrupts.caught is not None:
                interrupts.forward(interrupts.caught, None)

            def tee():
                for line in iter(child.stderr.readline, b""):
                    sys.stderr.write(line.decode("utf-8", "replace"))
                    sys.stderr.flush()
                    log.write(line)
                    log.flush()

            teer = threading.Thread(target=tee, daemon=True)
            teer.start()
            result = child.stdout.read()
            code = child.wait()
            teer.join()
            child.stdout.close()
            child.stderr.close()
        finally:
            if child.poll() is None:
                with suppress(ProcessLookupError):
                    os.killpg(child.pid, signal.SIGTERM)
                child.wait()
            interrupts.child = None
    (meta / f"{step}.result.json").write_bytes(result)
    return code


def write_index(ctx):
    """TIM-18: rewritten atomically after every step, so a crash leaves a valid partial index."""
    path = ctx["out"] / "timing-run.json"
    temporary = path.with_name(f".timing-run.json.tmp.{os.getpid()}")
    temporary.write_text(json.dumps(ctx["index"], indent=2) + "\n", encoding="utf-8")
    temporary.replace(path)


def move_overlays(ctx, step):
    """TIM-16: the overlay never stays beside the YAML, passed or failed."""
    meta = ctx["out"] / "meta"
    for kind in ("untraced", "profile"):
        source = overlay(ctx["yaml"], kind)
        if source.exists():
            name = (
                f"{step}.overlay.yaml"
                if kind == OVERLAY[step]
                else f"{step}.{kind}.overlay.yaml"
            )
            shutil.move(source, meta / name)


def step_record(step, **fields):
    record = {
        "id": step,
        "argv": None,
        "started_utc": None,
        "port": None,
        "status": "skipped",
        "esp_timing_exit": None,
        "exit_reason": None,
        "image": None,
        "factory_sha256": None,
    }
    record.update(fields)
    return record


def run_step(step, ctx, interrupts):
    """One esp_timing profile run; return (exit code, stop the ladder)."""
    record = step_record(step, status="failed")
    ctx["index"]["steps"].append(record)
    try:
        check_no_overlay(ctx["yaml"])
        board = resolve(ctx["board"]["name"])  # TIM-7: ports renumber on reset
        if board["mac"] != ctx["board"]["mac"]:
            raise Refusal(
                1,
                f"{ctx['board']['name']}: resolved to {board['mac']}, expected {ctx['board']['mac']}",
            )
    except Refusal as exc:
        record["exit_reason"] = str(exc)
        print(f"timing: {exc}", file=sys.stderr)
        return exc.code, True
    argv = step_argv(step, ctx, board)
    # A crash from here on leaves this reason in the partial index.
    record.update(
        argv=argv,
        port=board["port"],
        started_utc=now(),
        exit_reason="in progress (no result yet)",
    )
    write_index(ctx)
    # TIM-11: the board holds no known image until this step proves one.
    bench_lock.record_flash(board["name"])
    print(
        f"== timing {step} on {board['name']} ({board['mac']}) ==",
        file=sys.stderr,
        flush=True,
    )
    started = time.time()
    try:
        et_exit = run_child(argv, ctx, step, interrupts)
    except OSError as exc:
        record["exit_reason"] = f"esp_timing did not start: {exc}"
        move_overlays(ctx, step)
        return 1, True
    record.update(esp_timing_exit=et_exit, exit_reason=None)
    move_overlays(ctx, step)
    after = sha256(ctx["yaml"])
    ctx["index"]["yaml"]["sha256_after"] = after
    if et_exit in (0, 3):
        label = yaml_label(ctx["yaml"]) or ctx["yaml"].name
        image = f"esp_timing:{step}:{label} @{ctx['et_head'][:12]}"
        digest = factory_sha256(overlay(ctx["yaml"], OVERLAY[step]), started)
        bench_lock.record_flash(
            board["name"], image=image, sha256=digest, commit=ctx["commit"]
        )
        record.update(image=image, factory_sha256=digest)
    if interrupts.caught is not None:
        record["exit_reason"] = f"interrupted by signal {interrupts.caught}"
        return interrupts.code(), True
    code = STEP_CODE.get(et_exit, 1)
    record["status"] = "done" if et_exit in (0, 3) else "failed"
    if et_exit == 3:
        record["exit_reason"] = (
            "esp_timing exit 3: capture incomplete, outputs written and marked"
        )
    elif code:
        record["exit_reason"] = f"esp_timing exit {et_exit}"
    if after != ctx["index"]["yaml"]["sha256_before"]:
        record["exit_reason"] = "YAML changed during the step"
        return 1, True
    return code, code in (1, 2)


def run_ladder(ctx):
    """TIM-13/14/20: steps 1-3 in order; stop after 1 or 2, continue after esp_timing's 3."""
    index = ctx["index"]
    codes, causes = [], []
    stopper = None
    try:
        with Interrupts() as interrupts:
            for step in STEPS:
                if stopper is not None:
                    index["steps"].append(
                        step_record(step, exit_reason=f"ladder stopped at {stopper}")
                    )
                    continue
                if interrupts.caught is not None:
                    codes.append(interrupts.code())
                    stopper = "interrupt"
                    index["steps"].append(
                        step_record(step, exit_reason="ladder stopped at interrupt")
                    )
                    continue
                code, stop = run_step(step, ctx, interrupts)
                codes.append(code)
                causes.append((code, index["steps"][-1]["exit_reason"]))
                if stop:
                    stopper = step
                write_index(ctx)
    except bench_lock.LockError as exc:
        index["exit_code"], index["exit_reason"] = 3, f"bench lock: {exc}"
        index["finished_utc"] = now()
        write_index(ctx)
        raise
    special = [c for c in codes if c not in RANK]
    overall = special[0] if special else max(codes, key=RANK.get)
    # The reason of the first step that set the overall code; an interrupt names itself.
    reason = next(
        (r for c, r in causes if c == overall), f"interrupted (exit {overall})"
    )
    index["exit_code"], index["exit_reason"] = overall, (reason if overall else None)
    index["finished_utc"] = now()
    write_index(ctx)
    print(f"timing: exit {overall}; run dir {ctx['out']}", file=sys.stderr)
    return overall


def caller_entry(name, own_lock):
    """TIM-8: the token's entry holds the board and is ESPCars'; never write a foreign entry."""
    bench_lock.require_held(name)
    entry = bench_lock.holder(bench_lock.read())
    if not entry["owner"].startswith("espcars/"):
        raise bench_lock.LockError(
            f"BENCH_LOCK_TOKEN entry is owned by {entry['owner']}, not espcars/"
        )
    if own_lock and entry["owner"] != OWNER:
        raise bench_lock.LockError(
            f"--own-lock under an entry owned by {entry['owner']}"
        )
    return entry


def component_name(value):
    if not re.fullmatch(r"[a-z0-9_]+", value):
        raise argparse.ArgumentTypeError(f"{value!r}: not an ESPHome component name")
    return value


def positive(value):
    seconds = float(value)
    if not seconds > 0:
        raise argparse.ArgumentTypeError("--seconds must be positive")
    return seconds


def parser():
    parse = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parse.add_argument(
        "board", help="cyan | yellow | purple, or the full MAC of one of them"
    )
    parse.add_argument("yaml", type=Path, help="ESPHome YAML, used as is")
    parse.add_argument(
        "--component", action="extend", nargs="+", type=component_name, required=True
    )
    parse.add_argument(
        "--ladder",
        action="store_true",
        required=True,
        help="steps 1-3 (required in v1)",
    )
    parse.add_argument(
        "--seconds", type=positive, default=5.0, help="session length of every step"
    )
    parse.add_argument("--out", type=Path, help="new run dir outside the repo")
    parse.add_argument(
        "--dry-run",
        action="store_true",
        help="resolve, check, print the argvs; touch nothing",
    )
    # Internal: set when timing.py re-runs itself under bench_lock.run.
    parse.add_argument("--own-lock", action="store_true", help=argparse.SUPPRESS)
    return parse


def self_command(argv):
    """The re-run under bench_lock.run (host tests swap in a wrapper that fakes ports)."""
    return [sys.executable, str(Path(__file__).resolve()), *argv]


def preflight(args):
    et_root, et_head = esp_timing_checkout()
    check_lock_dir()
    yaml = args.yaml.expanduser().absolute()
    if not yaml.is_file():
        raise Refusal(2, f"{args.yaml}: no such YAML")
    board = resolve(args.board)
    out = run_dir(args.out, board, yaml, args.component, et_root)
    check_no_overlay(yaml)
    return {
        "et_root": et_root,
        "et_head": et_head,
        "yaml": yaml,
        "board": board,
        "out": out,
        "components": args.component,
        "seconds": args.seconds,
    }


def purpose(ctx):
    return f"timing.py ladder {'+'.join(ctx['components'])} {ctx['yaml'].stem} on {ctx['board']['name']}"


def ladder_in_session(ctx, argv, own_lock):
    entry = caller_entry(ctx["board"]["name"], own_lock)
    sha, dirty = espcars_commit()
    ctx["commit"] = None if sha is None else sha[:12] + ("+dirty" if dirty else "")
    ctx["env"] = child_env(ctx["et_root"])
    seconds = ctx["seconds"]
    label = yaml_label(ctx["yaml"])
    ctx["index"] = {
        "schema": SCHEMA,
        "started_utc": now(),
        "finished_utc": None,
        "argv": argv,
        "board": {key: ctx["board"][key] for key in ("name", "mac", "transport")},
        "yaml": {
            "path": label or str(ctx["yaml"]),
            "sha256_before": sha256(ctx["yaml"]),
            "sha256_after": None,
        },
        "components": ctx["components"],
        "seconds": int(seconds) if seconds.is_integer() else seconds,
        "espcars": {
            "commit": sha,
            "dirty": dirty,
            "esphome_version": esphome_version(),
        },
        "esp_timing": {
            "commit": ctx["et_head"],
            "min_commit": ESP_TIMING_MIN_COMMIT,
            "dirty": False,
            "esphome": esphome_command(ctx["et_root"]),
            "esphome_version": esphome_version(ctx["et_root"]),
        },
        "lock": {
            "mode": "own" if own_lock else "caller",
            "owner": entry["owner"],
            "purpose": entry["purpose"],
        },
        "steps": [],
        "exit_code": None,
        "exit_reason": None,
    }
    (ctx["out"] / "meta").mkdir(parents=True, exist_ok=True)
    write_index(ctx)
    return run_ladder(ctx)


@bench_lock.cli_guard
def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    args = parser().parse_args(argv)
    try:
        ctx = preflight(args)
    except Refusal as exc:
        print(f"timing: {exc}", file=sys.stderr)
        return exc.code
    if args.dry_run:
        print(f"run dir: {ctx['out']}")
        for step in STEPS:
            print(f"{step}: {shlex.join(step_argv(step, ctx, ctx['board']))}")
        return 0
    if bench_lock.TOKEN_ENV in os.environ:
        return ladder_in_session(ctx, argv, args.own_lock)
    if args.own_lock:
        raise bench_lock.LockError("--own-lock without BENCH_LOCK_TOKEN")
    # Q7: the one script that takes the lock for itself, only with no token set.
    child = [
        ctx["board"]["name"],
        str(ctx["yaml"]),
        "--component",
        *ctx["components"],
        "--ladder",
        "--seconds",
        seconds_text(ctx["seconds"]),
        "--out",
        str(ctx["out"]),
        "--own-lock",
    ]
    return bench_lock.run(
        [ctx["board"]["name"]], self_command(child), owner=OWNER, purpose=purpose(ctx)
    )


if __name__ == "__main__":
    sys.exit(main())
