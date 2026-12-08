#!/usr/bin/env python3
"""Run the pinned upstream language-schema dumper in a disposable ESPHome tree.

Upstream discovers components by scanning loader.CORE_COMPONENTS_PATH, not the
external_components search path. Copy the installed package and overlay our
components there, then run upstream unchanged in a fresh process so extraction
is enabled before any component import. Never modify the installed package.

Run: .venv/bin/python script/check_language_schema.py
For offline use, --upstream-script (or ESPCARS_UPSTREAM_SCHEMA_SCRIPT) accepts a copy of
https://raw.githubusercontent.com/esphome/esphome/2026.11.0/script/build_language_schema.py
Verified scripts are cached under .cache/language-schema/ by tag and SHA256.
The cache is per worktree.
Any download failure (including HTTP/SSL errors) is unavailable locally; the reason is printed.
All dumps and copied sources are temporary. Known findings are tolerated;
--report-only is a compatibility alias for this same policy, never a bypass.
Setup/dump failures, new findings and stale known findings fail. Bumping the ESPHome pin requires
reading the new upstream script and updating its checksum here.
"""

import argparse
import ast
import hashlib
from importlib.metadata import version
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from urllib.error import URLError
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]
SCRIPT_HASHES = {
    "2026.11.0": "d58e8df76a0031cfa36d1ccfb94eb55b26a7e518d33f1198f1ea19c55034c4d4",
}
COPY_IGNORE = shutil.ignore_patterns("__pycache__", "*.pyc")
CACHE_DIR = ROOT / ".cache" / "language-schema"
KNOWN_FINDINGS = {
    ("Missing CONFIG_SCHEMA in dump: can_gateway.binary_sensor", "cg#10 in #135"),
    ("Missing CONFIG_SCHEMA in dump: can_gateway.sensor", "cg#10 in #135"),
    ("Missing CONFIG_SCHEMA in dump: can_gateway.text_sensor", "cg#10 in #135"),
    ("Missing CONFIG_SCHEMA in dump: uds.sensor", "uds#10 in #133"),
}


class ScriptUnavailable(RuntimeError):
    """No cached script and the download is unavailable."""


def pinned_version(root: Path) -> str:
    requirements = (root / "requirements_test.txt").read_text(encoding="utf-8")
    match = re.search(r"^esphome==([\w.]+)$", requirements, re.MULTILINE)
    if match is None:
        raise ValueError("Missing exact ESPHome pin in requirements_test.txt")
    pin = match.group(1)
    if version("esphome") != pin:
        raise ValueError(
            f"Install requirements_test.txt: expected ESPHome {pin}, found {version('esphome')}"
        )
    return pin


def upstream_script(pin: str, source: Path | None) -> bytes:
    expected = SCRIPT_HASHES.get(pin)
    if expected is None:
        raise ValueError(
            f"Read upstream build_language_schema.py at {pin} and update SCRIPT_HASHES"
        )
    cache = CACHE_DIR / f"{pin}-{expected}.py"
    if source is not None:
        content = source.read_bytes()
    elif cache.is_file():
        content = cache.read_bytes()
    else:
        url = f"https://raw.githubusercontent.com/esphome/esphome/{pin}/script/build_language_schema.py"
        try:
            with urlopen(url, timeout=30) as response:
                content = response.read()
        except (URLError, OSError) as error:
            raise ScriptUnavailable(
                f"no cached upstream script for ESPHome {pin}; download failed: {error}"
            ) from error
    if hashlib.sha256(content).hexdigest() != expected:
        if source is None and cache.is_file():
            raise ValueError(
                f"Upstream script checksum does not match ESPHome {pin}: "
                f"cache {cache}; delete it to re-download"
            )
        raise ValueError(f"Upstream script checksum does not match ESPHome {pin}")
    if not cache.is_file():
        cache.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=cache.parent) as directory:
            temporary = Path(directory) / "script.py"
            temporary.write_bytes(content)
            temporary.replace(cache)
    return content


def expected_modules(root: Path) -> dict[str, set[str]]:
    """Hubs plus file- and directory-shaped platforms with their own schemas."""
    modules = {}
    for hub in sorted((root / "components").glob("*/__init__.py")):
        domain = hub.parent.name
        modules[domain] = {domain}
        for path in sorted(hub.parent.iterdir()):
            if path.name == "__init__.py":
                continue
            source = path / "__init__.py" if path.is_dir() else path
            if source.suffix != ".py" or not source.is_file():
                continue
            tree = ast.parse(source.read_text(encoding="utf-8"))
            if any(
                isinstance(node, ast.Name)
                and node.id == "CONFIG_SCHEMA"
                or isinstance(node, ast.FunctionDef)
                and node.name == "CONFIG_SCHEMA"
                for node in ast.walk(tree)
            ):
                modules[domain].add(f"{domain}.{path.stem}")
    if not modules:
        raise ValueError("No owned components discovered")
    return modules


def check_dump(output: Path, modules: dict[str, set[str]]) -> list[str]:
    errors = []
    for domain, expected in modules.items():
        path = output / f"{domain}.json"
        if not path.is_file():
            errors.append(f"Missing component dump: {domain}")
            continue
        bundle = json.loads(path.read_text(encoding="utf-8"))
        errors.extend(
            f"Missing CONFIG_SCHEMA in dump: {module}"
            for module in sorted(expected)
            if not isinstance(bundle, dict)
            or not bundle.get(module, {}).get("schemas", {}).get("CONFIG_SCHEMA")
        )
    return errors


def run_dump(root: Path, script: bytes, modules: dict[str, set[str]]) -> list[str]:
    import esphome

    with tempfile.TemporaryDirectory(prefix="espcars-language-schema-") as directory:
        temporary = Path(directory)
        package = temporary / "esphome"
        shutil.copytree(Path(esphome.__file__).parent, package, ignore=COPY_IGNORE)
        for domain in modules:
            target = package / "components" / domain
            # Replace a colliding built-in in the copy, so no stale files survive.
            if target.exists():
                shutil.rmtree(target)
            shutil.copytree(root / "components" / domain, target, ignore=COPY_IGNORE)
        entrypoint = temporary / "build_language_schema.py"
        entrypoint.write_bytes(script)
        output = temporary / "output"
        output.mkdir()
        result = subprocess.run(
            [sys.executable, str(entrypoint), "--output-path", str(output)],
            cwd=temporary,
            env={
                **os.environ,
                "PYTHONPATH": str(temporary),
                "PYTHONDONTWRITEBYTECODE": "1",
            },
            capture_output=True,
            text=True,
            check=False,
            timeout=180,
        )
        print(result.stdout, end="")
        print(result.stderr, end="", file=sys.stderr)
        if result.returncode:
            return [f"Upstream schema dump exited {result.returncode}"]
        return check_dump(output, modules)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--upstream-script",
        type=Path,
        default=os.environ.get("ESPCARS_UPSTREAM_SCHEMA_SCRIPT"),
        help="Offline copy of the pinned upstream script (env: ESPCARS_UPSTREAM_SCHEMA_SCRIPT)",
    )
    parser.add_argument(
        "--report-only",
        action="store_true",
        help="Compatibility alias: only known findings are tolerated, as by default",
    )
    parser.add_argument(
        "--prepare-script",
        action="store_true",
        help="Prepare verified script only; exit 75 (EX_TEMPFAIL) if uncached and download unavailable (check.sh preflight)",
    )
    args = parser.parse_args(argv)
    started = time.monotonic()
    try:
        pin = pinned_version(ROOT)
        script = upstream_script(pin, args.upstream_script)
        if args.prepare_script:
            return 0
        modules = expected_modules(ROOT)
        errors = run_dump(ROOT, script, modules)
        known = dict(KNOWN_FINDINGS)
        for error in errors:
            status = f"known ({known[error]})" if error in known else "NEW"
            print(f"language-schema: {status}: {error}", file=sys.stderr)
        # A failed or incomplete dump cannot establish that known debt disappeared.
        resolved_findings = (
            known.keys() - set(errors)
            if all(
                error.startswith("Missing CONFIG_SCHEMA in dump: ") for error in errors
            )
            else set()
        )
        for resolved in sorted(resolved_findings):
            print(
                f"language-schema: ERROR: {resolved} disappeared; "
                f"remove it from KNOWN_FINDINGS ({known[resolved]})"
            )
        print(
            f"language-schema: ESPHome {pin}, {len(modules)} components, "
            f"{sum(len(names) - 1 for names in modules.values())} platforms, "
            f"{len(errors)} findings ({time.monotonic() - started:.2f}s)"
        )
        return int(
            bool(resolved_findings) or any(error not in known for error in errors)
        )
    except (
        OSError,
        ValueError,
        RuntimeError,
        TypeError,
        subprocess.SubprocessError,
    ) as error:
        print(
            f"language-schema: ERROR: {error} ({time.monotonic() - started:.2f}s)",
            file=sys.stderr,
        )
        return 75 if args.prepare_script and isinstance(error, ScriptUnavailable) else 1


if __name__ == "__main__":
    sys.exit(main())
