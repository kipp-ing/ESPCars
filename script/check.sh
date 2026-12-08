#!/usr/bin/env bash
# Fast quality gate: run before every commit (CI runs the same plus compiles).
set -euo pipefail
cd "$(dirname "$0")/.."

PY=.venv/bin/python
if [ ! -x "$PY" ]; then
  echo "No .venv — run: python3 -m venv .venv && .venv/bin/pip install -r requirements_test.txt -r requirements_lint.txt" >&2
  exit 1
fi

echo "== no private data =="
"$PY" script/check_no_private_data.py

echo "== documentation schema coverage =="
"$PY" script/check_docs.py

echo "== generated CODEOWNERS =="
"$PY" script/build_codeowners.py --check

echo "== vendored skills =="
"$PY" script/vendor_skills.py verify

echo "== upstream skills drift (report-only) =="
"$PY" script/vendor_skills.py drift

echo "== pytest =="
"$PY" -m pytest -q

# gateway_core.h runs in the RX ISR and is unit-tested on the host; CI has its
# own job for this, so keep it here or the two gates drift apart.
echo "== host tests =="
make -C tests/host

# Every fuzz target replays its seed corpus, then a fixed-seed mutation run under
# ASan+UBSan (Q3, #129). CI's host-tests job runs the same command, blocking.
echo "== fuzz smoke =="
make -C tests/host fuzz-smoke

echo "== clang-format =="
# Share pre-commit's full C/C++ scope and byte-exact exclusions.
"$PY" script/lint_report.py --only clang-format --summary

# HA glue for custom_components/sdlog_relay needs its own venv (a pinned HA);
# CI always runs it, locally only when .venv-ha exists.
if [ -x .venv-ha/bin/python ]; then
  echo "== sdlog_relay HA glue =="
  .venv-ha/bin/python -m pytest -c tests_ha/pytest.ini tests_ha -q
else
  echo "== sdlog_relay HA glue: skipped (no .venv-ha; see tests_ha/requirements.txt) =="
fi

echo "== esphome config =="
"$PY" script/test_build_components.py config > /dev/null

# Only an unavailable download with no cache can skip locally. Invalid scripts,
# setup errors, dump failures and new findings block; CI has no skip preflight.
echo "== upstream language-schema dump =="
if "$PY" script/check_language_schema.py --prepare-script; then
  "$PY" script/check_language_schema.py
else
  status=$?
  if [ "$status" -eq 75 ]; then
    echo "SKIP language-schema: upstream script unavailable (no verified cache and download failed; see reason above)"
  else
    exit "$status"
  fi
fi

# All clean source/configuration hooks block locally and in CI.
# clang-tidy analyzes available local builds and skips missing/stale targets.
# CI's compile matrix runs --strict on every target; all targets block.
# CI uses this runner with requirements_lint.txt. Fixers use temporary copies.
echo "== source and hook lint (pins: requirements_lint.txt) =="
"$PY" script/lint_report.py --only ruff ruff-format pyupgrade yamllint end-of-file-fixer trailing-whitespace hook-config ci-custom clang-tidy --summary

# This commit-time hook rejects main, including legitimate post-merge CI runs.
# Keep it advisory here too so local and CI gates agree.
echo "== protected-branch hook (report-only) =="
"$PY" script/lint_report.py --only no-commit-to-branch --report-only --summary
echo "For details, run: .venv/bin/python script/lint_report.py"

echo "All checks passed."
