"""External-safe constant checks and build-fixture package checks."""

from pathlib import Path
import re

import pytest
import yaml

from script import ci_custom


@pytest.mark.parametrize(
    ("definition", "home", "value"),
    [
        ('CONF_ID: str = "id"  # canonical core name\n', "esphome.const", "'id'"),
        ('CONF_ENABLED = "enabled"\n', "esphome.components.const", "'enabled'"),
        ('CONF_ID = "different_value"\n', "esphome.const", "'different_value'"),
        ('UNIT_SECOND: str = "s"\n', "esphome.const", "'s'"),
    ],
)
def test_installed_constant_homes(definition, home, value):
    errors = ci_custom.check_content(Path("components/demo/__init__.py"), definition)
    errors = [error for error in errors if error.check.endswith("from-const-py")]
    assert len(errors) == 1
    assert home in errors[0].message
    assert value in errors[0].message
    assert errors[0].line == 1


@pytest.mark.parametrize(
    "content",
    [
        'CONF_Q4_EXTERNAL_ONLY = "q4_external_only"\n',
        'UNIT_Q4_EXTERNAL_ONLY = "q4"\n',
        '# CONF_ID = "id"\n',
        "description = 'CONF_ID = \"id\"'\n",
        'def helper():\n    CONF_ID = "id"\n',
        'class Helper:\n    CONF_ID = "id"\n',
        "from esphome.components.const import CONF_ENABLED\n",
    ],
)
def test_external_constants_and_other_scopes_are_allowed(content):
    errors = ci_custom.check_content(Path("components/demo/__init__.py"), content)
    assert not any(error.check.endswith("from-const-py") for error in errors)


@pytest.mark.parametrize(
    "name", ["test", "test-variant", "validate", "validate-variant"]
)
@pytest.mark.parametrize("key", ["uart", "uart_115200"])
def test_fixture_variants_use_bus_directory_as_key(name, key):
    path = Path(f"tests/components/demo/{name}.esp32-idf.yaml")
    content = f"packages:\n  {key}: !include ../../test_build_components/common/uart_115200/esp32-idf.yaml\n"
    errors = ci_custom.check_content(path, content)
    assert any(error.check == "test-package-key-matches-bus" for error in errors) == (
        key != "uart_115200"
    )


def test_cli_scans_build_fixtures(tmp_path, monkeypatch, capsys):
    monkeypatch.chdir(tmp_path)
    path = Path("tests/components/demo/test.esp32-idf.yaml")
    path.parent.mkdir(parents=True)
    path.write_text(
        "packages:\n  uart: !include ../../test_build_components/common/uart_115200/esp32-idf.yaml\n",
        encoding="utf-8",
    )
    monkeypatch.setattr(
        ci_custom.subprocess, "check_output", lambda *a, **kw: f"100644 abc 0\t{path}\0"
    )
    assert ci_custom.main([]) == 1
    assert f"{path}:2: [test-package-key-matches-bus]" in capsys.readouterr().out


def test_list_checks_does_not_need_git(monkeypatch, capsys):
    def no_git(*args, **kwargs):
        pytest.fail("--list-checks must work outside a Git checkout")

    monkeypatch.setattr(ci_custom.subprocess, "check_output", no_git)
    assert ci_custom.main(["--list-checks"]) == 0
    output = capsys.readouterr().out
    assert output.splitlines()[:-1] == ci_custom.CHECK_IDS
    assert output.endswith("TOTAL: 39 checks\n")


def test_commit_hook_includes_build_fixtures():
    root = Path(__file__).resolve().parents[2]
    config = yaml.safe_load(
        (root / ".pre-commit-config.yaml").read_text(encoding="utf-8")
    )
    hook = next(
        h for repo in config["repos"] for h in repo["hooks"] if h["id"] == "ci-custom"
    )
    assert re.search(hook["files"], "tests/components/demo/test-variant.esp32-idf.yaml")
    assert re.search(hook["files"], "components/demo/__init__.py")
    assert not re.search(hook["files"], "tests/host/test_demo.cpp")
