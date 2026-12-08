"""Wiring of the host fuzz targets (Q3, #129) into the Makefile, the corpus tree and CI.

fuzz-smoke is the blocking gate and must stay inside a Required-checks job. The libFuzzer
job was report-only until it had run with zero findings; #211 made it block every PR, and
since 2026-12-08 (Jan) it runs nightly and on demand instead, outside Required checks. It
must still not swallow its own failure, so a finding turns the scheduled run red. Every
target needs a seed corpus, or the smoke driver has nothing to mutate.
"""

from pathlib import Path
import re

import yaml

ROOT = Path(__file__).resolve().parents[2]
HOST = ROOT / "tests/host"


def _jobs():
    return yaml.safe_load(
        (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
    )["jobs"]


def _targets():
    return sorted(
        p.stem.removeprefix("fuzz_")
        for p in HOST.glob("fuzz_*.cpp")
        if p.name != "fuzz_driver.cpp"
    )


def test_fuzz_smoke_blocks_inside_a_required_job():
    jobs = _jobs()
    host = jobs["host-tests"]
    assert not host.get("continue-on-error", False)
    assert "host-tests" in jobs["required-checks"]["needs"]
    steps = [s for s in host["steps"] if "fuzz-smoke" in s.get("run", "")]
    assert len(steps) == 1
    assert steps[0]["run"].strip() == "make -C tests/host fuzz-smoke"
    assert not steps[0].get("continue-on-error", False)
    assert "if" not in steps[0]


def test_libfuzzer_job_runs_nightly_and_fails_loudly():
    jobs = _jobs()
    fuzz = jobs["fuzz"]
    assert fuzz["name"] == "Fuzz"
    assert not fuzz.get("continue-on-error", False)
    # Nightly, not per PR: a skipped need would read as a pass, so it is not required.
    assert "fuzz" not in jobs["required-checks"]["needs"]
    assert fuzz["if"] == (
        "github.event_name == 'schedule' || github.event_name == 'workflow_dispatch'"
    )
    workflow = yaml.safe_load(
        (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
    )
    # PyYAML reads the bare `on:` key as boolean True.
    assert workflow[True]["schedule"] == [{"cron": "17 2 * * *"}]
    assert "workflow_dispatch" in workflow[True]
    for step in fuzz["steps"]:
        assert not step.get("continue-on-error", False), step.get("name")
    runs = "\n".join(s.get("run", "") for s in fuzz["steps"])
    assert "libclang-rt-dev" in runs
    assert re.search(r"make -C tests/host fuzz FUZZ_TIME=60\b", runs)
    upload = next(s for s in fuzz["steps"] if "upload-artifact" in s.get("uses", ""))
    assert upload["if"] == "${{ always() }}"
    assert "tests/host/build-fuzz/artifacts/" in upload["with"]["path"]


def test_fuzz_targets_stay_out_of_the_default_test_run():
    makefile = (HOST / "Makefile").read_text(encoding="utf-8")
    test_rule = re.search(r"^test: (.*)$", makefile, re.MULTILINE)
    assert test_rule is not None
    assert "FUZZ" not in test_rule.group(1)
    # test_*.cpp is the default suite's glob; a target named fuzz_* can never join it.
    assert "$(wildcard test_*.cpp)" in makefile
    assert "$(filter-out fuzz_driver.cpp,$(sort $(wildcard fuzz_*.cpp)))" in makefile


def test_every_target_has_a_small_seed_corpus():
    targets = _targets()
    assert {
        "ccp",
        "collection",
        "isotp",
        "lin",
        "portal",
        "sdlog",
        "uds_catalog",
        "uds_response",
    } <= set(targets)
    for name in targets:
        corpus = HOST / "fuzz/corpus" / name
        seeds = [p for p in corpus.iterdir() if p.is_file()] if corpus.is_dir() else []
        assert 1 <= len(seeds) <= 20, f"{name}: {len(seeds)} seeds"
        for seed in seeds:
            assert seed.stat().st_size <= 4096, seed


def test_known_crashes_are_never_replayed_by_the_blocking_run():
    makefile = (HOST / "Makefile").read_text(encoding="utf-8")
    recipe = makefile.split("fuzz-smoke-run:", 1)[1].split("\n\n", 1)[0]
    assert "fuzz/corpus/$$name" in recipe
    assert "crashes" not in recipe


def _recipe(makefile: str, target: str) -> str:
    return makefile.split(f"\n{target}:", 1)[1].split("\n\n", 1)[0]


def test_fuzz_smoke_refuses_zero_iterations_and_a_stale_corpus():
    recipe = _recipe((HOST / "Makefile").read_text(encoding="utf-8"), "fuzz-smoke-run")
    # FUZZ_ITERATIONS=0 (or a typo) would skip the mutation loop and the reach check.
    assert re.search(r'case "\$\(FUZZ_ITERATIONS\)" in .*\|0\|', recipe)
    # The checked-in corpus must be exactly what gen_seeds.cpp writes: nothing hand-edited,
    # stale or private (check_no_private_data.py scans gen_seeds.cpp as source).
    assert "$(FUZZ_SEED_GEN) $(BUILD)/corpus-check" in recipe
    assert "diff -r fuzz/corpus $(BUILD)/corpus-check" in recipe


def test_libfuzzer_job_is_bounded_and_reports_its_make_status():
    fuzz = _jobs()["fuzz"]
    assert fuzz["timeout-minutes"] == 30
    run = next(s for s in fuzz["steps"] if "FUZZ_TIME=60" in s.get("run", ""))
    summary = next(
        s for s in fuzz["steps"] if "GITHUB_STEP_SUMMARY" in s.get("run", "")
    )
    # A broken build must never read as an empty "no findings" table, and a failing run
    # (a red nightly run) must still get its summary.
    assert "pipefail" in run["run"]
    assert summary["if"] == "${{ !cancelled() }}"
    assert f"steps.{run['id']}.outcome" in summary["run"]
    assert "^FAILED: " in summary["run"]
    assert "#211" in (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
    recipe = _recipe((HOST / "Makefile").read_text(encoding="utf-8"), "fuzz-run")
    assert "-timeout=25" in recipe
    # The job blocks only because fuzz-run exits nonzero after any failed target.
    assert "exit $$failed" in recipe


def test_private_data_scan_reads_the_fuzz_tree_as_bytes(tmp_path):
    from script import check_no_private_data as gate

    # Spliced so this file never holds the marker as one run of characters (see the gate).
    marker = ("fort" + "two").encode()
    blob = b"\x00\xff\xfe" + marker + b"\x80\x01"
    hits = {}
    for rel in (
        "tests/host/fuzz/corpus/demo/seed",
        "tests/host/fuzz/crashes/demo/crash-1234",
        "tests/host/other/blob",  # outside the fuzz tree and no text suffix: not read
    ):
        path = tmp_path / rel
        path.parent.mkdir(parents=True)
        path.write_bytes(blob)
        hits[rel] = gate.scan([path], root=tmp_path)
    assert len(hits["tests/host/fuzz/corpus/demo/seed"]) == 1
    assert len(hits["tests/host/fuzz/crashes/demo/crash-1234"]) == 1
    assert hits["tests/host/other/blob"] == []
    # Every checked-in seed is in the gate's file list and read as bytes.
    tracked = {p.relative_to(ROOT) for p in gate.tracked_files()}
    seeds = [p for p in (HOST / "fuzz/corpus").rglob("*") if p.is_file()]
    assert seeds
    for seed in seeds:
        rel = seed.relative_to(ROOT)
        assert rel in tracked and gate.scan_as_bytes(rel), rel
