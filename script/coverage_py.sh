#!/usr/bin/env bash
# Report-only production Python coverage; propagate pytest/tooling failures.
set -euo pipefail
cd "$(dirname "$0")/.."

PYTHON=${PYTHON:-.venv/bin/python}
mkdir -p coverage/python
export COVERAGE_FILE="$PWD/coverage/python/.coverage"
"$PYTHON" -m coverage erase
"$PYTHON" -m pytest tests/ -q --cov --cov-config=pyproject.toml \
  --cov-report=term --cov-report=xml:coverage/python/coverage.xml \
  --cov-report=html:coverage/python/html --cov-fail-under=0
