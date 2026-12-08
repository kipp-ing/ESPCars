"""Known schema debt must never hide a new omission or a failed dump."""

import hashlib
import io
from pathlib import Path
import subprocess
from urllib.error import URLError

import pytest
import yaml

from script import check_language_schema as gate


@pytest.fixture
def prepared_gate(monkeypatch):
    monkeypatch.setattr(gate, "pinned_version", lambda _: "2026.11.0")
    monkeypatch.setattr(gate, "expected_modules", lambda _: {"demo": {"demo"}})
    monkeypatch.setattr(gate, "upstream_script", lambda *args: b"")


@pytest.mark.parametrize("flags", [[], ["--report-only"]])
@pytest.mark.parametrize("extra", [None, "Missing CONFIG_SCHEMA in dump: demo.sensor"])
def test_known_debt_and_fifth_omission(
    prepared_gate, monkeypatch, capsys, flags, extra
):
    findings = sorted(dict(gate.KNOWN_FINDINGS))
    if extra:
        findings.append(extra)
    monkeypatch.setattr(gate, "run_dump", lambda *args: findings)
    assert gate.main(flags) == int(extra is not None)
    output = capsys.readouterr()
    assert "known (cg#10 in #135)" in output.err
    assert "known (uds#10 in #133)" in output.err
    assert ("NEW:" in output.err) == (extra is not None)


@pytest.mark.parametrize("flags", [[], ["--report-only"]])
@pytest.mark.parametrize("all_resolved", [False, True])
def test_stale_known_findings_fail(
    prepared_gate, monkeypatch, capsys, flags, all_resolved
):
    findings = sorted(dict(gate.KNOWN_FINDINGS))
    resolved = findings.pop()
    monkeypatch.setattr(
        gate, "run_dump", lambda *args: [] if all_resolved else findings
    )
    assert gate.main(flags) == 1
    output = capsys.readouterr().out
    assert f"ERROR: {resolved} disappeared; remove it from KNOWN_FINDINGS" in output


@pytest.mark.parametrize("flags", [[], ["--report-only"]])
@pytest.mark.parametrize("failure", ["nonzero", "exception"])
def test_dump_crash_always_fails(prepared_gate, monkeypatch, capsys, flags, failure):
    def crash(*args):
        if failure == "exception":
            raise TypeError("dump crashed")
        return ["Upstream schema dump exited 1"]

    monkeypatch.setattr(gate, "run_dump", crash)
    assert gate.main(flags) == 1
    assert "remove it from KNOWN_FINDINGS" not in capsys.readouterr().out


@pytest.fixture
def audited_script(monkeypatch):
    content = b"# audited upstream script\n"
    monkeypatch.setattr(
        gate, "SCRIPT_HASHES", {"test": hashlib.sha256(content).hexdigest()}
    )
    return content


def unavailable(*args, **kwargs):
    raise URLError("offline test")


def test_verified_download_is_reused_offline(monkeypatch, audited_script):
    calls = []

    def download(*args, **kwargs):
        calls.append(args)
        return io.BytesIO(audited_script)

    monkeypatch.setattr(gate, "urlopen", download)
    assert gate.upstream_script("test", None) == audited_script
    assert len(calls) == 1
    digest = hashlib.sha256(audited_script).hexdigest()
    cache = gate.CACHE_DIR / f"test-{digest}.py"
    assert cache.read_bytes() == audited_script
    monkeypatch.setattr(gate, "urlopen", unavailable)
    assert gate.upstream_script("test", None) == audited_script
    cache.write_bytes(b"corrupt cache")
    with pytest.raises(ValueError, match="checksum does not match"):
        gate.upstream_script("test", None)


def test_bad_download_never_enters_cache(monkeypatch, audited_script):
    monkeypatch.setattr(gate, "urlopen", lambda *args, **kwargs: io.BytesIO(b"bad"))
    with pytest.raises(ValueError, match="checksum does not match"):
        gate.upstream_script("test", None)
    assert not gate.CACHE_DIR.exists()


def test_corrupt_cache_names_path_and_requires_manual_removal(
    monkeypatch, audited_script, capsys
):
    digest = hashlib.sha256(audited_script).hexdigest()
    cache = gate.CACHE_DIR / f"test-{digest}.py"
    cache.parent.mkdir(parents=True)
    cache.write_bytes(b"corrupt cache")
    monkeypatch.setattr(gate, "pinned_version", lambda _: "test")
    monkeypatch.setattr(gate, "urlopen", unavailable)
    assert gate.main(["--prepare-script"]) == 1
    output = capsys.readouterr().err
    assert "checksum does not match" in output
    assert str(cache) in output
    assert "delete it to re-download" in output
    assert cache.read_bytes() == b"corrupt cache"


@pytest.mark.parametrize("flags", [["--unknown-flag"], ["--prepare-script-renamed"]])
def test_unknown_flag_cannot_skip_preflight(flags):
    with pytest.raises(SystemExit) as error:
        gate.main(["--prepare-script", *flags])
    assert error.value.code == 2
    assert error.value.code != 75


@pytest.mark.parametrize(
    "flags, status", [([], 1), (["--report-only"], 1), (["--prepare-script"], 75)]
)
def test_uncached_offline_fails_except_local_preflight(
    monkeypatch, audited_script, capsys, flags, status
):
    monkeypatch.setattr(gate, "pinned_version", lambda _: "test")
    monkeypatch.setattr(gate, "urlopen", unavailable)
    assert gate.main(flags) == status
    assert "no cached upstream script" in capsys.readouterr().err


@pytest.mark.parametrize("flags", [[], ["--report-only"], ["--prepare-script"]])
def test_checksum_errors_always_fail(monkeypatch, audited_script, flags):
    monkeypatch.setattr(gate, "pinned_version", lambda _: "test")
    monkeypatch.setattr(gate, "urlopen", lambda *args, **kwargs: io.BytesIO(b"bad"))
    assert gate.main(flags) == 1


def test_explicit_and_environment_script_overrides(
    monkeypatch, tmp_path, audited_script
):
    source = tmp_path / "audited.py"
    source.write_bytes(audited_script)
    monkeypatch.setattr(gate, "pinned_version", lambda _: "test")
    monkeypatch.setattr(gate, "urlopen", unavailable)
    monkeypatch.setenv("ESPCARS_UPSTREAM_SCHEMA_SCRIPT", str(source))
    assert gate.main(["--prepare-script"]) == 0
    monkeypatch.setenv("ESPCARS_UPSTREAM_SCHEMA_SCRIPT", str(tmp_path / "missing.py"))
    assert gate.main(["--prepare-script", "--upstream-script", str(source)]) == 0
    assert gate.main(["--prepare-script"]) == 1


def test_ci_schema_step_is_blocking_and_cannot_skip():
    root = Path(__file__).resolve().parents[2]
    workflow = yaml.safe_load(
        (root / ".github/workflows/ci.yml").read_text(encoding="utf-8")
    )
    step = next(
        step
        for step in workflow["jobs"]["validate"]["steps"]
        if "check_language_schema.py" in step.get("run", "")
    )
    assert not step.get("continue-on-error", False)
    assert step["run"] == "python script/check_language_schema.py"


@pytest.mark.parametrize(
    "preflight, dump, expected, skipped",
    [
        (75, 1, 0, True),
        (2, 0, 2, False),
        (1, 0, 1, False),
        (0, 1, 1, False),
        (0, 0, 0, False),
    ],
)
def test_check_sh_skips_only_script_unavailability(
    tmp_path, preflight, dump, expected, skipped
):
    root = Path(__file__).resolve().parents[2]
    check = (root / "script/check.sh").read_text(encoding="utf-8")
    block = check.split('echo "== upstream language-schema dump =="', 1)[1].split(
        "# All clean source/configuration hooks", 1
    )[0]
    runner = tmp_path / "python"
    runner.write_text(
        '#!/bin/sh\nif [ "$2" = "--prepare-script" ]; then\n'
        f"  exit {preflight}\nfi\nexit {dump}\n",
        encoding="utf-8",
    )
    runner.chmod(0o755)
    result = subprocess.run(
        [
            "bash",
            "-c",
            'set -euo pipefail\nPY="$1"\n' + block,
            "schema-check",
            str(runner),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == expected
    assert ("SKIP language-schema:" in result.stdout) == skipped
