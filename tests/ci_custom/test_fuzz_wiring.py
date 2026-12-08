"""Wiring of the host fuzz targets (Q3, #129) into the Makefile, the corpus tree and CI.

fuzz-smoke is the blocking gate and must stay inside a Required-checks job; the libFuzzer
job is report-only until it has run with zero findings, so it must neither block nor be
required. Every target needs a seed corpus, or the smoke driver has nothing to mutate.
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


def test_libfuzzer_job_is_report_only_and_not_required():
    jobs = _jobs()
    fuzz = jobs["fuzz"]
    assert fuzz["name"] == "Fuzz (report-only)"
    assert fuzz["continue-on-error"] is True
    assert "fuzz" not in jobs["required-checks"]["needs"]
    runs = "\n".join(s.get("run", "") for s in fuzz["steps"])
    assert "libclang-rt-dev" in runs
    assert re.search(r"make -C tests/host fuzz FUZZ_TIME=60\b", runs)
    upload = next(s for s in fuzz["steps"] if "upload-artifact" in s.get("uses", ""))
    assert upload["if"] == "${{ !cancelled() }}"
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
