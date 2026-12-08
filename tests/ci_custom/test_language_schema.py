"""The schema gate must detect omissions and run only against a disposable copy."""

import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys

import pytest
import yaml

from script import check_language_schema as gate


def test_discover_file_and_directory_platforms(tmp_path):
    hub = tmp_path / "components" / "demo"
    hub.mkdir(parents=True)
    (hub / "__init__.py").write_text("DOMAIN = 'demo'\n", encoding="utf-8")
    (hub / "sensor.py").write_text(
        "def CONFIG_SCHEMA(config):\n    return config\n", encoding="utf-8"
    )
    (hub / "binary_sensor").mkdir()
    (hub / "binary_sensor" / "__init__.py").write_text(
        "CONFIG_SCHEMA = None\n", encoding="utf-8"
    )
    (hub / "helper.py").write_text("VALUE = 1\n", encoding="utf-8")
    assert gate.expected_modules(tmp_path) == {
        "demo": {"demo", "demo.sensor", "demo.binary_sensor"}
    }


def test_no_owned_components_is_an_error(tmp_path):
    with pytest.raises(ValueError, match="No owned components"):
        gate.expected_modules(tmp_path)


@pytest.mark.parametrize("missing", [None, "file", "hub", "platform", "schema"])
def test_missing_hub_platform_and_schema_fail(tmp_path, missing):
    schema = {"schemas": {"CONFIG_SCHEMA": {"schema": {"config_vars": {}}}}}
    bundle = {"demo": schema, "demo.sensor": schema}
    if missing == "hub":
        del bundle["demo"]
    elif missing == "platform":
        del bundle["demo.sensor"]
    elif missing == "schema":
        bundle["demo.sensor"] = {"schemas": {}}
    if missing != "file":
        (tmp_path / "demo.json").write_text(json.dumps(bundle), encoding="utf-8")
    errors = gate.check_dump(tmp_path, {"demo": {"demo", "demo.sensor"}})
    assert bool(errors) == (missing is not None)
    if missing == "schema":
        assert errors == ["Missing CONFIG_SCHEMA in dump: demo.sensor"]


@pytest.mark.parametrize("installed", ["2026.11.0", "2026.10.0"])
def test_installed_version_must_match_pin(tmp_path, monkeypatch, installed):
    (tmp_path / "requirements_test.txt").write_text(
        "esphome==2026.11.0\n", encoding="utf-8"
    )
    monkeypatch.setattr(gate, "version", lambda _: installed)
    if installed == "2026.11.0":
        assert gate.pinned_version(tmp_path) == installed
    else:
        with pytest.raises(ValueError, match="expected ESPHome 2026.11.0"):
            gate.pinned_version(tmp_path)


def test_offline_script_is_verified(tmp_path, monkeypatch):
    source = tmp_path / "build_language_schema.py"
    content = b"# audited upstream script\n"
    source.write_bytes(content)
    monkeypatch.setattr(
        gate, "SCRIPT_HASHES", {"test": hashlib.sha256(content).hexdigest()}
    )
    assert gate.upstream_script("test", source) == content
    source.write_bytes(b"# different script\n")
    with pytest.raises(ValueError, match="checksum does not match"):
        gate.upstream_script("test", source)
    with pytest.raises(ValueError, match="update SCRIPT_HASHES"):
        gate.upstream_script("unreviewed-tag", source)


def test_download_uses_pinned_tag(monkeypatch):
    content = b"# audited upstream script\n"
    monkeypatch.setattr(
        gate, "SCRIPT_HASHES", {"test": hashlib.sha256(content).hexdigest()}
    )

    def download(url, timeout):
        assert (
            url
            == "https://raw.githubusercontent.com/esphome/esphome/test/script/build_language_schema.py"
        )
        assert timeout == 30
        return io.BytesIO(content)

    monkeypatch.setattr(gate, "urlopen", download)
    assert gate.upstream_script("test", None) == content


@pytest.mark.parametrize("returncode", [0, 1])
def test_dump_uses_copy_and_propagates_upstream_failure(
    tmp_path, monkeypatch, returncode
):
    import esphome

    installed = tmp_path / "installed" / "esphome"
    builtin = installed / "components" / "demo"
    builtin.mkdir(parents=True)
    (installed / "__init__.py").write_text("", encoding="utf-8")
    (builtin / "stale.py").write_text(
        "# must not survive the overlay\n", encoding="utf-8"
    )
    source = tmp_path / "components" / "demo"
    source.mkdir(parents=True)
    original = b"# external component\n"
    (source / "__init__.py").write_bytes(original)
    monkeypatch.setattr(esphome, "__file__", str(installed / "__init__.py"))
    locations = []

    def dump(command, *, cwd, env, **kwargs):
        locations.append(cwd)
        assert command[0] == sys.executable
        assert Path(command[1]).read_bytes() == b"# upstream, unchanged\n"
        assert env["PYTHONPATH"] == str(cwd)
        assert (
            cwd / "esphome" / "components" / "demo" / "__init__.py"
        ).read_bytes() == original
        assert not (cwd / "esphome" / "components" / "demo" / "stale.py").exists()
        schema = {"demo": {"schemas": {"CONFIG_SCHEMA": {"type": "schema"}}}}
        (Path(command[-1]) / "demo.json").write_text(
            json.dumps(schema), encoding="utf-8"
        )
        return subprocess.CompletedProcess(command, returncode, "dump output\n", "")

    monkeypatch.setattr(gate.subprocess, "run", dump)
    errors = gate.run_dump(tmp_path, b"# upstream, unchanged\n", {"demo": {"demo"}})
    assert errors == (["Upstream schema dump exited 1"] if returncode else [])
    assert (builtin / "stale.py").is_file()
    assert (source / "__init__.py").read_bytes() == original
    assert not locations[0].exists()


@pytest.mark.parametrize("report_only", [False, True])
@pytest.mark.parametrize("findings", [[], ["Missing component dump: demo"]])
def test_cli_findings_exit_codes(monkeypatch, capsys, report_only, findings):
    monkeypatch.setattr(gate, "pinned_version", lambda _: "2026.11.0")
    monkeypatch.setattr(gate, "expected_modules", lambda _: {"demo": {"demo"}})
    monkeypatch.setattr(gate, "upstream_script", lambda *args: b"")
    monkeypatch.setattr(gate, "run_dump", lambda *args: findings)
    monkeypatch.setattr(
        gate, "KNOWN_FINDINGS", {}
    )  # no known debt: only `findings` count
    # --report-only is an alias of the known-findings policy: an unknown finding fails either way.
    assert gate.main(["--report-only"] if report_only else []) == int(bool(findings))
    assert f"{len(findings)} findings" in capsys.readouterr().out


def test_report_only_does_not_hide_setup_errors(monkeypatch, capsys):
    def fail(_):
        raise ValueError("pin mismatch")

    monkeypatch.setattr(gate, "pinned_version", fail)
    assert gate.main(["--report-only"]) == 1
    assert "ERROR: pin mismatch" in capsys.readouterr().err


def test_schema_gate_blocks_in_local_and_ci_gates():
    root = Path(__file__).resolve().parents[2]
    workflow = yaml.safe_load(
        (root / ".github/workflows/ci.yml").read_text(encoding="utf-8")
    )
    step = next(
        s
        for s in workflow["jobs"]["validate"]["steps"]
        if "check_language_schema.py" in s.get("run", "")
    )
    assert "continue-on-error" not in step
    assert step["run"] == "python script/check_language_schema.py"
    assert '"$PY" script/check_language_schema.py\n' in (
        root / "script/check.sh"
    ).read_text(encoding="utf-8")
    assert "#135" in (root / ".github/workflows/ci.yml").read_text(encoding="utf-8")
