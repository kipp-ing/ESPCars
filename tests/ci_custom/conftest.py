"""Keep schema-script caches and overrides isolated from the developer's setup."""

import pytest

from script import check_language_schema as gate


@pytest.fixture(autouse=True)
def isolated_schema_cache(tmp_path, monkeypatch):
    monkeypatch.setattr(gate, "CACHE_DIR", tmp_path / "schema-cache")
    monkeypatch.delenv("ESPCARS_UPSTREAM_SCHEMA_SCRIPT", raising=False)
