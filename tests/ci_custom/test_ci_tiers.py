"""CI tiers (Jan, 2026-12-08): fast jobs on every PR, heavy jobs on the full tier only.

A component PR into train/<wave> and a docs-only PR into main get the fast jobs; the
train PR into main, any other code PR into main and every push, schedule or dispatch get
all of them. Required checks must still report on every run, and a job the tier skipped
must read as passed while a failed or cancelled one fails it.
"""

import os
from pathlib import Path
import subprocess

import pytest
import yaml

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = ROOT / ".github/workflows/ci.yml"
FULL = "needs.changes.outputs.full_ci == 'true'"
FAST = {"validate", "host-tests", "clang-format", "upstream-lint", "ha-integration"}
HEAVY = {"host-tsan", "component-targets", "hil-images", "clang-tidy", "size-delta"}
NIGHTLY = {"fuzz", "coverage"}


def _jobs():
    return yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))["jobs"]


def _needs(job):
    needs = job.get("needs", [])
    return [needs] if isinstance(needs, str) else needs


def test_fast_jobs_run_on_every_pr():
    jobs = _jobs()
    for name in FAST | {"changes"}:
        assert "if" not in jobs[name], name


def test_heavy_jobs_run_on_the_full_tier_only():
    jobs = _jobs()
    for name in HEAVY:
        assert "changes" in _needs(jobs[name]), name
        assert FULL in jobs[name]["if"], name
    # compile inherits the tier from component-targets: a skipped need skips it.
    assert "component-targets" in _needs(jobs["compile"])
    assert "if" not in jobs["compile"]
    for name in NIGHTLY:
        assert jobs[name]["if"] == (
            "github.event_name == 'schedule' || github.event_name == 'workflow_dispatch'"
        )


def test_required_checks_cover_every_gating_job():
    jobs = _jobs()
    required = jobs["required-checks"]
    assert required["if"] == "always()"
    # size-delta is report-only; fuzz and coverage are nightly.
    assert set(required["needs"]) == set(jobs) - {"required-checks", "size-delta"} - (
        NIGHTLY
    )
    script = required["steps"][0]["run"]
    assert "contains(needs.*.result, 'failure')" in script
    assert "contains(needs.*.result, 'cancelled')" in script
    assert "skipped" not in script


def test_bench_ring_images_compile_except_cyan():
    job = _jobs()["hil-images"]
    configs = job["strategy"]["matrix"]["config"]
    assert configs == ["tests/hil/ring-yellow.yaml", "tests/hil/ring-purple.yaml"]
    assert all((ROOT / config).is_file() for config in configs)
    run = "\n".join(step.get("run", "") for step in job["steps"])
    assert 'python -m esphome compile "$CONFIG"' in run
    # Cyan's usb_pd fork is a local path (#95): the image cannot build in CI.
    assert "#95" in WORKFLOW.read_text(encoding="utf-8")


def _git(repo, *args):
    subprocess.run(
        ["git", "-c", "user.name=t", "-c", "user.email=t@t", *args],
        cwd=repo,
        check=True,
        capture_output=True,
    )


@pytest.fixture
def merge_repo(tmp_path):
    """A PR merge commit like actions/checkout's: first parent = base-branch tip."""

    def make(*changed):
        repo = tmp_path / "repo"
        repo.mkdir()
        _git(repo, "init", "-q", "-b", "main")
        (repo / "README.md").write_text("base\n")
        _git(repo, "add", ".")
        _git(repo, "commit", "-q", "-m", "base")
        _git(repo, "checkout", "-q", "-b", "pr")
        for name in changed:
            path = repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("change\n")
        _git(repo, "add", ".")
        _git(repo, "commit", "-q", "-m", "pr")
        _git(repo, "checkout", "-q", "main")
        (repo / "base-only.txt").write_text("moved on\n")
        _git(repo, "add", ".")
        _git(repo, "commit", "-q", "-m", "base moves")
        _git(repo, "merge", "-q", "--no-ff", "-m", "merge", "pr")
        return repo

    return make


def _run_tier(repo, event, base_ref=""):
    step = next(s for s in _jobs()["changes"]["steps"] if s.get("id") == "tier")
    output = repo.parent / "github_output"
    env = {
        **os.environ,
        "EVENT": event,
        "BASE_REF": base_ref,
        "GITHUB_OUTPUT": str(output),
        "GITHUB_STEP_SUMMARY": str(repo.parent / "summary"),
    }
    result = subprocess.run(
        ["bash", "-c", step["run"]],
        check=False,
        cwd=repo,
        env=env,
        capture_output=True,
        text=True,
    )
    return result, output


def _tier(repo, event, base_ref=""):
    result, output = _run_tier(repo, event, base_ref)
    assert result.returncode == 0, result.stderr
    return output.read_text().strip()


@pytest.mark.parametrize(
    ("event", "base_ref", "changed", "full"),
    [
        ("pull_request", "train/w3", ["components/x/x.cpp"], "false"),
        ("pull_request", "main", ["docs/a.md", "tests/hil/HIL.md"], "false"),
        ("pull_request", "main", ["docs/esphome.io/components/x.mdx"], "false"),
        ("pull_request", "main", ["docs/a.md", "components/x/x.cpp"], "true"),
        ("pull_request", "main", [".github/workflows/ci.yml"], "true"),
        ("push", "", ["docs/a.md"], "true"),
        ("schedule", "", ["docs/a.md"], "true"),
        ("workflow_dispatch", "", ["docs/a.md"], "true"),
    ],
)
def test_tier_selection(merge_repo, event, base_ref, changed, full):
    # The base branch's own later commit (base-only.txt) never counts as the PR's change.
    assert _tier(merge_repo(*changed), event, base_ref) == f"full_ci={full}"


def test_tier_fails_when_the_diff_fails(tmp_path):
    repo = tmp_path / "shallow"
    repo.mkdir()
    _git(repo, "init", "-q", "-b", "main")
    (repo / "x.cpp").write_text("x\n")
    _git(repo, "add", ".")
    _git(repo, "commit", "-q", "-m", "only")
    result, output = _run_tier(repo, "pull_request", "main")
    # No HEAD^1: a missing base must fail the tier job, not skip the heavy jobs.
    assert result.returncode != 0
    assert not output.exists()
