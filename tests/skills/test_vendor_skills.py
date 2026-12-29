"""Offline contract tests for the pinned upstream skills and ESPCars review rules."""

import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

import pytest
import yaml

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "vendor_skills", ROOT / "script/vendor_skills.py"
)
vendor = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(vendor)
VENDORED = (
    "code-review",
    "silent-failure-review",
    "component-codegen",
    "config-validation",
    "component-tests",
    "embedded-memory",
    "automations",
    "breaking-changes",
)
LOCAL = (
    "espcars-review-context",
    "espcars-tx-safety",
    "espcars-isr-iram",
    "espcars-no-private-data",
    "espcars-led-rule",
)
EXCLUDED = ("hardware-test", "display-test", "mipi-display-review", "pr-workflow")


def git(checkout, *args):
    return subprocess.check_output(
        ["git", "-C", str(checkout), *args], text=True
    ).strip()


def commit(checkout):
    git(checkout, "add", ".")
    git(
        checkout,
        "-c",
        "user.name=Fixture",
        "-c",
        "user.email=fixture@example.invalid",
        "-c",
        "commit.gpgsign=false",
        "commit",
        "-qm",
        "fixture",
    )


@pytest.fixture
def upstream(tmp_path):
    """A complete tiny upstream; no test needs network or the developer checkout."""
    checkout = tmp_path / "upstream"
    checkout.mkdir()
    git(checkout, "init", "-q", "-b", "dev")
    for name in (*VENDORED, *EXCLUDED):
        path = checkout / ".agents/skills" / name / "SKILL.md"
        path.parent.mkdir(parents=True)
        path.write_text(
            f"---\nname: {name}\ndescription: Fixture skill.\n---\n\n# Fixture\n",
            encoding="utf-8",
        )
    (checkout / "LICENSE").write_text(
        "## MIT License\n\nCopyright fixture\n\nPermission fixture.\n\n## GPLv3 License\n",
        encoding="utf-8",
    )
    commit(checkout)
    return checkout


@pytest.fixture
def mirror(tmp_path, upstream):
    root = tmp_path / "mirror"
    (root / ".agents/skills/espcars-fixture").mkdir(parents=True)
    (root / ".agents/skills/espcars-fixture/SKILL.md").write_bytes(b"local bytes\n")
    manifest = {
        "repo": str(upstream),
        "branch": "dev",
        "commit": "0" * 40,
        "commit_date": "2000-01-01T00:00:00+00:00",
        "vendored_date": "2000-01-01",
        "vendored": dict.fromkeys(VENDORED, {"SKILL.md": "0" * 64}),
        "excluded": dict.fromkeys(EXCLUDED, "Fixture exclusion"),
        "excluded_trees": dict.fromkeys(EXCLUDED, "0" * 40),
    }
    assert vendor.update(root, manifest, upstream) == 0
    return root


def invoke(root, *args):
    """Exercise the same main entry point and exit status as the CLI."""
    return vendor.main(list(args), root=root)


def test_verify_clean(mirror, capsys):
    assert invoke(mirror, "verify") == 0
    assert "verify: 0 findings" in capsys.readouterr().out


@pytest.mark.parametrize(
    "kind",
    ["missing", "extra", "excluded_present", "unknown_dir", "modified", "missing_file"],
)
def test_verify_detects(mirror, capsys, kind):
    skill = mirror / ".agents/skills/code-review"
    named = ".agents/skills/code-review/SKILL.md"
    if kind == "missing":
        shutil.rmtree(skill)
        named = ".agents/skills/code-review"
    elif kind == "extra":
        (skill / "extra.txt").write_bytes(b"extra\n")
        named = ".agents/skills/code-review/extra.txt"
    elif kind == "excluded_present":
        (mirror / ".agents/skills/hardware-test").mkdir()
        named = ".agents/skills/hardware-test"
    elif kind == "unknown_dir":
        (mirror / ".agents/skills/unknown").mkdir()
        named = ".agents/skills/unknown"
    elif kind == "modified":
        path = skill / "SKILL.md"
        data = bytearray(path.read_bytes())
        data[-2] ^= 1
        path.write_bytes(data)
    else:
        (skill / "SKILL.md").unlink()
    assert invoke(mirror, "verify") == 1
    assert named in capsys.readouterr().out


@pytest.mark.parametrize("command", ["verify", "drift"])
def test_bad_manifest_is_blocking(mirror, capsys, command):
    path = mirror / ".agents/upstream.json"
    manifest = json.loads(path.read_text(encoding="utf-8"))
    manifest["commit"] = "invalid"
    path.write_text(json.dumps(manifest), encoding="utf-8")
    assert invoke(mirror, command) == 1
    assert "invalid commit" in capsys.readouterr().err


def test_manifest_classifies_all_skills():
    manifest = vendor.load_manifest(ROOT)
    assert set(manifest["vendored"]) == set(VENDORED)
    assert set(manifest["excluded"]) == set(EXCLUDED)
    assert manifest["branch"] == "dev"
    assert manifest["repo"] == "https://github.com/esphome/esphome"


def test_upstream_md_matches_manifest():
    manifest = vendor.load_manifest(ROOT)
    text = (ROOT / ".agents/UPSTREAM.md").read_text(encoding="utf-8")
    assert re.search(r"Commit: `([a-f0-9]{40})`", text).group(1) == manifest["commit"]
    assert manifest["commit_date"] in text


def test_claude_skills_symlink():
    path = ROOT / ".claude/skills"
    assert path.is_symlink()
    assert path.readlink().as_posix() == "../.agents/skills"
    mode = git(ROOT, "ls-files", "-s", ".claude/skills")
    assert mode.startswith("120000 "), (
        "orchestrator must stage .claude/skills as mode 120000"
    )
    for name in (*VENDORED, *LOCAL):
        assert (path / name / "SKILL.md").is_file(), name


@pytest.mark.parametrize("name", (*VENDORED, *LOCAL))
def test_skill_frontmatter(name):
    text = (ROOT / ".agents/skills" / name / "SKILL.md").read_text(encoding="utf-8")
    assert text.startswith("---\n")
    frontmatter = yaml.safe_load(text.split("---\n", 2)[1])
    assert frontmatter["name"] == name
    assert 0 < len(frontmatter["description"].strip()) <= 1024
    if name in LOCAL:
        assert "when" in frontmatter["description"].lower()


def unresolved_refs(context):
    refs = set()
    for name in VENDORED:
        text = (ROOT / ".agents/skills" / name / "SKILL.md").read_text(encoding="utf-8")
        refs.update(
            set(re.findall(r"`([a-z]+(?:-[a-z]+)*)`", text)) & {*VENDORED, *EXCLUDED}
        )
    return refs - set(VENDORED) - set(re.findall(r"`([a-z]+(?:-[a-z]+)*)`", context))


def test_cross_refs_resolved():
    context = (ROOT / ".agents/skills/espcars-review-context/SKILL.md").read_text(
        encoding="utf-8"
    )
    assert not unresolved_refs(context)
    # Removing the excluded-skills mapping must invalidate the cross-reference check.
    without_mapping = re.sub(
        r"- A hardware test report.*?(?=\n- PR hygiene)", "", context, flags=re.DOTALL
    )
    assert unresolved_refs(without_mapping) >= {"hardware-test", "mipi-display-review"}


@pytest.mark.parametrize("name", LOCAL)
def test_skill_links_resolve(name):
    path = ROOT / ".agents/skills" / name / "SKILL.md"
    links = re.findall(r"\]\(([^)]+)\)", path.read_text(encoding="utf-8"))
    assert links
    for link in links:
        if not link.startswith("https://"):
            assert (path.parent / link.split("#", 1)[0]).exists(), link


def test_no_private_data_skill():
    spec = importlib.util.spec_from_file_location(
        "privacy", ROOT / "script/check_no_private_data.py"
    )
    privacy = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(privacy)
    text = (ROOT / ".agents/skills/espcars-no-private-data/SKILL.md").read_text(
        encoding="utf-8"
    )
    assert all(not pattern.search(text) for pattern, _ in privacy.PATTERNS)


def test_agents_md_round_table():
    section = (
        (ROOT / "AGENTS.md")
        .read_text(encoding="utf-8")
        .split("## Review rounds\n", 1)[1]
    )
    # Column names and severity values of the round record, not skills.
    record_words = {"sev", "fix", "blocker", "should", "nit"}
    names = set(re.findall(r"`([a-z]+(?:-[a-z]+)*)`", section)) - record_words
    directories = {
        path.name
        for path in (ROOT / ".agents/skills").iterdir()
        if path.is_dir() and path.name != "ki-ping"  # method skill, no review skill
    }
    assert names == directories
    assert all(
        (ROOT / ".agents/skills" / name / "SKILL.md").is_file() for name in names
    )


def test_drift_identical(mirror, upstream, capsys):
    assert invoke(mirror, "drift", "--upstream", str(upstream)) == 0
    report = capsys.readouterr().out
    assert f"drift: 0 findings vs dev@{git(upstream, 'rev-parse', 'HEAD')}" in report
    assert all(f"{name}: unchanged" in report for name in VENDORED)


def test_drift_changed(mirror, upstream, capsys):
    (upstream / ".agents/skills/code-review/SKILL.md").write_bytes(b"changed\n")
    commit(upstream)
    assert invoke(mirror, "drift", "--upstream", str(upstream)) == 0
    report = capsys.readouterr().out
    assert "code-review: changed (SKILL.md)" in report
    assert "drift: 1 findings" in report


def test_drift_unclassified(mirror, upstream, capsys):
    path = upstream / ".agents/skills/new-skill/SKILL.md"
    path.parent.mkdir()
    path.write_bytes(b"new\n")
    commit(upstream)
    assert invoke(mirror, "drift", "--upstream", str(upstream)) == 0
    assert "new-skill: unclassified" in capsys.readouterr().out


def test_drift_removed_and_excluded(mirror, upstream, capsys):
    shutil.rmtree(upstream / ".agents/skills/code-review")
    (upstream / ".agents/skills/hardware-test/SKILL.md").write_bytes(b"changed\n")
    commit(upstream)
    assert invoke(mirror, "drift", "--upstream", str(upstream)) == 0
    report = capsys.readouterr().out
    assert "code-review: removed upstream" in report
    assert "info: excluded hardware-test: changed" in report
    assert "drift: 1 findings" in report


def test_drift_unreachable(mirror, tmp_path, capsys, monkeypatch):
    monkeypatch.delenv("ESPCARS_SKILLS_OFFLINE", raising=False)
    # A missing local repository is an unreachable URL without opening a socket.
    assert (
        invoke(mirror, "drift", "--upstream", (tmp_path / "absent.git").as_uri()) == 0
    )
    assert "drift: skipped (" in capsys.readouterr().out


def test_drift_timeout_budget(mirror, monkeypatch, capsys):
    monkeypatch.delenv("ESPCARS_SKILLS_OFFLINE", raising=False)
    remaining = []
    clock = iter([100.0, 100.0, 106.0, 112.0])
    monkeypatch.setattr(vendor.time, "monotonic", lambda: next(clock))

    def timed_git(checkout, *args, timeout=None):
        remaining.append(timeout)
        if "clone" in args:
            Path(args[-1]).mkdir()
        if "checkout" in args:
            raise subprocess.TimeoutExpired("git", timeout)
        return ""

    monkeypatch.setattr(vendor, "git", timed_git)
    assert invoke(mirror, "drift", "--upstream", "fixture") == 0
    assert remaining == [15, 9, 3]
    assert "timeout after at most 15 s" in capsys.readouterr().out


def test_drift_tool_error(mirror, monkeypatch, capsys):
    def missing_git(*args, **kwargs):
        raise FileNotFoundError("git missing")

    monkeypatch.setattr(vendor, "git", missing_git)
    assert invoke(mirror, "drift", "--upstream", str(mirror)) == 1
    assert "git missing" in capsys.readouterr().err


def test_drift_git_option_error_is_blocking(mirror, monkeypatch, capsys):
    def broken_git(*args, **kwargs):
        raise subprocess.CalledProcessError(129, "git", stderr="error: unknown option")

    monkeypatch.setattr(vendor, "git", broken_git)
    assert invoke(mirror, "drift", "--upstream", str(mirror)) == 1
    assert "drift: error:" in capsys.readouterr().err


def test_git_timeout_terminates_helpers(tmp_path):
    git(tmp_path, "init", "-q")
    started = time.monotonic()
    with pytest.raises(subprocess.TimeoutExpired):
        vendor.git(tmp_path, "-c", "alias.pause=!sleep 5", "pause", timeout=0.05)
    assert time.monotonic() - started < 1


def snapshot(root):
    return {
        path.relative_to(root).as_posix(): path.read_bytes()
        for path in root.rglob("*")
        if path.is_file()
    }


def test_update_idempotent(mirror, upstream):
    git(mirror, "init", "-q")
    commit(mirror)
    before = snapshot(mirror / ".agents")
    for _ in range(2):
        assert invoke(mirror, "update", "--from", str(upstream)) == 0
        assert snapshot(mirror / ".agents") == before
        assert git(mirror, "status", "--porcelain") == ""
    assert invoke(mirror, "verify") == 0


def test_update_bumps_and_preserves_local(mirror, upstream):
    old = vendor.load_manifest(mirror)["commit"]
    (upstream / ".agents/skills/code-review/SKILL.md").write_bytes(
        b"new upstream bytes\n"
    )
    commit(upstream)
    assert invoke(mirror, "update", "--from", str(upstream)) == 0
    manifest = vendor.load_manifest(mirror)
    assert manifest["commit"] != old
    assert manifest["commit"] == git(upstream, "rev-parse", "HEAD")
    assert manifest["commit"] in (mirror / ".agents/UPSTREAM.md").read_text(
        encoding="utf-8"
    )
    assert (
        mirror / ".agents/skills/espcars-fixture/SKILL.md"
    ).read_bytes() == b"local bytes\n"
    assert invoke(mirror, "verify") == 0


@pytest.mark.parametrize("dirty", ["untracked", ".agents/skills/code-review/SKILL.md"])
def test_update_refuses_dirty(mirror, upstream, capsys, dirty):
    before = snapshot(mirror)
    (upstream / dirty).write_bytes(b"dirty\n")
    assert invoke(mirror, "update", "--from", str(upstream)) == 1
    assert "dirty" in capsys.readouterr().err
    assert snapshot(mirror) == before


def test_update_rejects_unclassified(mirror, upstream, capsys):
    before = snapshot(mirror)
    path = upstream / ".agents/skills/new-skill/SKILL.md"
    path.parent.mkdir()
    path.write_bytes(b"new\n")
    commit(upstream)
    assert invoke(mirror, "update", "--from", str(upstream)) == 1
    assert "unclassified" in capsys.readouterr().err
    assert snapshot(mirror) == before


def test_wiring_parity():
    check = (ROOT / "script/check.sh").read_text(encoding="utf-8")
    ci = yaml.safe_load((ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8"))
    job = ci["jobs"]["upstream-lint"]
    commands = "\n".join(step.get("run", "") for step in job["steps"])
    for text in (check, commands):
        assert "script/vendor_skills.py verify" in text
        assert "script/vendor_skills.py drift" in text
        assert text.index("script/vendor_skills.py verify") < text.index(
            "script/vendor_skills.py drift"
        )
    verify_line = next(
        line for line in check.splitlines() if "script/vendor_skills.py verify" in line
    )
    assert "||" not in verify_line
    assert re.search(r"^set -[a-z]*e[a-z]*(?:\s|$)", check, re.MULTILINE)
    assert 'tee -a "$GITHUB_STEP_SUMMARY"' in commands
    drift_step = next(
        step for step in job["steps"] if "vendor_skills.py drift" in step.get("run", "")
    )
    assert drift_step["shell"] == "bash"  # GitHub's explicit bash enables pipefail.
    assert "upstream-lint" in ci["jobs"]["required-checks"]["needs"]


def test_vendored_excluded_from_mutating_hooks():
    config = yaml.safe_load(
        (ROOT / ".pre-commit-config.yaml").read_text(encoding="utf-8")
    )
    exclusion = re.compile(config["exclude"])
    for name in VENDORED:
        assert exclusion.search(f".agents/skills/{name}/SKILL.md")
    for name in LOCAL:
        assert not exclusion.search(f".agents/skills/{name}/SKILL.md")


def test_verify_cli(mirror):
    # A subprocess checks the executable entry point and root discovery as well.
    (mirror / "script").mkdir()
    shutil.copyfile(
        ROOT / "script/vendor_skills.py", mirror / "script/vendor_skills.py"
    )
    result = subprocess.run(
        [sys.executable, str(mirror / "script/vendor_skills.py"), "verify"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 0, result.stderr
    assert "verify: 0 findings" in result.stdout


def test_context_maps_pr_comments():
    context = (ROOT / ".agents/skills/espcars-review-context/SKILL.md").read_text(
        encoding="utf-8"
    )
    assert "esphome/esphome/pulls" in context
    assert "repos/kipp-ing/ESPCars/pulls/<n>/comments" in context
    assert "gh pr view <n> --comments" in context
    assert "Reviewers A and B skip" in context
    assert "only the Verifier may read earlier round records" in context


def test_verify_ignores_desktop_metadata(mirror, capsys):
    for directory in (mirror / ".agents/skills", mirror / ".agents/skills/code-review"):
        (directory / ".DS_Store").write_bytes(b"desktop metadata")
    assert invoke(mirror, "verify") == 0
    assert "verify: 0 findings" in capsys.readouterr().out
    (mirror / ".agents/skills/code-review/extra.txt").write_bytes(b"extra\n")
    assert invoke(mirror, "verify") == 1
    assert ".agents/skills/code-review/extra.txt: added" in capsys.readouterr().out


def test_verify_top_level_classifies_directories_only(mirror):
    (mirror / ".agents/skills/README.md").write_bytes(b"metadata\n")
    assert invoke(mirror, "verify") == 0


def test_drift_missing_branch(mirror, upstream, capsys):
    assert (
        invoke(mirror, "drift", "--upstream", str(upstream), "--branch", "nosuch") == 1
    )
    assert "Remote branch nosuch not found" in capsys.readouterr().err


@pytest.mark.parametrize("classification", ["vendored", "excluded"])
def test_update_classified_new_skill(mirror, upstream, capsys, classification):
    skill = upstream / ".agents/skills/new-skill/SKILL.md"
    skill.parent.mkdir()
    skill.write_bytes(b"new upstream skill\n")
    commit(upstream)
    manifest_path = mirror / ".agents/upstream.json"
    manifest = vendor.load_manifest(mirror)
    manifest[classification]["new-skill"] = (
        {} if classification == "vendored" else "Not needed here."
    )
    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
    # Placeholders are allowed only while preparing an update.
    assert invoke(mirror, "verify") == 1
    assert invoke(mirror, "drift", "--upstream", str(upstream)) == 1
    assert invoke(mirror, "update", "--from", str(upstream)) == 0
    completed = vendor.load_manifest(mirror)
    assert completed["commit"] == git(upstream, "rev-parse", "HEAD")
    if classification == "vendored":
        assert completed["vendored"]["new-skill"] == vendor.file_hashes(skill.parent)
        assert (
            mirror / ".agents/skills/new-skill/SKILL.md"
        ).read_bytes() == skill.read_bytes()
    else:
        assert completed["excluded_trees"]["new-skill"] == git(
            upstream, "rev-parse", "HEAD:.agents/skills/new-skill"
        )
        assert not (mirror / ".agents/skills/new-skill").exists()
    assert invoke(mirror, "verify") == 0
    capsys.readouterr()
    assert invoke(mirror, "drift", "--upstream", str(upstream)) == 0
    assert "drift: 0 findings" in capsys.readouterr().out
    note = (mirror / ".agents/UPSTREAM.md").read_text(encoding="utf-8")
    assert f"The {len(completed['vendored'])} vendored directories" in note
    assert f"The {len(completed['excluded'])} excluded skills" in note
    assert (
        "add the name to `vendored` as `{}` or to `excluded` with a reason, then update"
        in note
    )


def test_vendor_functions_have_annotations():
    import ast

    module = ast.parse((ROOT / "script/vendor_skills.py").read_text(encoding="utf-8"))
    functions = [node for node in ast.walk(module) if isinstance(node, ast.FunctionDef)]
    assert functions
    for node in functions:
        arguments = [*node.args.posonlyargs, *node.args.args, *node.args.kwonlyargs]
        if node.args.vararg:
            arguments.append(node.args.vararg)
        if node.args.kwarg:
            arguments.append(node.args.kwarg)
        assert node.returns is not None, node.name
        assert all(arg.annotation is not None for arg in arguments), node.name


def test_isr_links_are_final():
    text = (ROOT / ".agents/skills/espcars-isr-iram/SKILL.md").read_text(
        encoding="utf-8"
    )
    assert "live URL checks remain required" not in text
    assert (
        "v6.1.1/esp32/api-reference/system/intr_alloc.html#iram-safe-interrupt-handlers"
        in text
    )
    assert "v6.1.1/esp32/api-guides/external-ram.html#restrictions" in text


@pytest.mark.parametrize("status", [0, 1])
def test_ci_drift_summary_fenced(tmp_path, status):
    import os

    ci = yaml.safe_load((ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8"))
    step = next(
        step
        for step in ci["jobs"]["upstream-lint"]["steps"]
        if "vendor_skills.py drift" in step.get("run", "")
    )
    executable = tmp_path / "python"
    executable.write_text(
        f"#!/bin/sh\nprintf 'fixture drift report\\n'\nexit {status}\n",
        encoding="utf-8",
    )
    executable.chmod(0o755)
    summary = tmp_path / "summary.md"
    result = subprocess.run(
        ["bash", "-eo", "pipefail", "-c", step["run"]],
        env={
            **os.environ,
            "PATH": f"{tmp_path}{os.pathsep}{os.environ['PATH']}",
            "GITHUB_STEP_SUMMARY": str(summary),
        },
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == status
    assert summary.read_text(encoding="utf-8") == "```text\nfixture drift report\n```\n"


def test_upstream_md_is_generated():
    note = (ROOT / ".agents/UPSTREAM.md").read_text(encoding="utf-8")
    license_text = note.split("## MIT License\n\n", 1)[1]
    assert note == vendor.provenance(vendor.load_manifest(ROOT), license_text)
