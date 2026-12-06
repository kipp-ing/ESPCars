#!/usr/bin/env python3
"""Upload a rig YAML within a held session, recording the image left behind."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import time

import bench_lock
from ports import mutation_board

REPO = Path(__file__).resolve().parents[2]
ESPHOME = REPO / ".venv/bin/esphome"


def commit_id():
    try:
        sha = subprocess.run(
            ["git", "rev-parse", "--short=8", "HEAD"],
            cwd=REPO,
            capture_output=True,
            text=True,
            check=True,
        ).stdout.strip()
        dirty = subprocess.run(
            ["git", "diff", "--quiet", "HEAD", "--"],
            cwd=REPO,
            check=False,
        ).returncode
        if dirty not in (0, 1):
            return None
        return f"ESPCars@{sha}" + ("+dirty" if dirty else "")
    except (OSError, subprocess.CalledProcessError):
        return None


def factory_sha256(config, started):
    # ESPHome's per-YAML sidecar supplies the resolved node name, including
    # package/substitution overrides. Never hash a different node's build.
    try:
        storage = config.parent / ".esphome/storage" / f"{config.name}.json"
        node = json.loads(storage.read_text(encoding="utf-8"))["name"]
        if not isinstance(node, str) or Path(node).name != node:
            return None
        build = config.parent / ".esphome/build" / node
        bins = list(build.rglob("*factory*.bin"))
        if len(bins) != 1 or bins[0].stat().st_mtime < started:
            return None
        return hashlib.sha256(bins[0].read_bytes()).hexdigest()
    except (OSError, ValueError, KeyError, TypeError):
        return None


def flash(board, yaml):
    bench_lock.require_held(board)
    config = (REPO / yaml).resolve()
    image = config.relative_to(REPO).as_posix()
    # Probe can reset Purple too: invalidate the old proof before any mutation.
    bench_lock.record_flash(board)
    identity = mutation_board(board)
    print(f"== Flashing {board} ({image}) on {identity['port']} ==", flush=True)
    started = time.time()
    result = subprocess.run(
        [str(ESPHOME), "run", "--no-logs", str(config), "--device", identity["port"]],
        cwd=REPO,
        check=False,
    )
    if result.returncode == 0:
        bench_lock.record_flash(
            board,
            image=image,
            sha256=factory_sha256(config, started),
            commit=commit_id(),
        )
    return result.returncode


@bench_lock.cli_guard
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board")
    parser.add_argument("yaml")
    args = parser.parse_args()
    return flash(args.board, args.yaml)


if __name__ == "__main__":
    sys.exit(main())
