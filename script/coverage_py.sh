#!/usr/bin/env bash
# Report-only production Python coverage; propagate pytest/tooling failures.
set -euo pipefail
cd "$(dirname "$0")/.."

PYTHON=${PYTHON:-.venv/bin/python}
# coverage's subprocess patch needs its startup hook in this interpreter's
# active site-packages; importing coverage alone does not establish that.
"$PYTHON" - <<'PY'
from pathlib import Path
import site
import sys

sites = site.getsitepackages()
if site.ENABLE_USER_SITE:
    sites.append(site.getusersitepackages())
active = {Path(path).resolve() for path in sys.path}
hooks = [
    hook
    for folder in sites
    if Path(folder).resolve() in active
    for hook in Path(folder).glob("*.pth")
    if "coverage.process_startup" in hook.read_text()
    and "COVERAGE_PROCESS_CONFIG" in hook.read_text()
]
if not hooks:
    sys.exit(
        f"ERROR: subprocess coverage cannot work for {sys.executable}: "
        "coverage's .pth startup hook is missing from its active site-packages.\n"
        "Reinstall coverage into that venv:\n"
        f"  {sys.executable} -m pip install --force-reinstall --no-deps coverage"
    )
PY
mkdir -p coverage/python
export COVERAGE_FILE="$PWD/coverage/python/.coverage"
"$PYTHON" -m coverage erase
"$PYTHON" -m pytest tests/ -q --cov --cov-config=pyproject.toml \
  --cov-report=term --cov-report=xml:coverage/python/coverage.xml \
  --cov-report=html:coverage/python/html --cov-fail-under=0
