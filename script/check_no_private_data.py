#!/usr/bin/env python3
"""Fail if any tracked or non-ignored new file names a real vehicle, a real bench's diagnostic
data, or a sibling private repo by path (docs/CONVENTIONS.md's data-hygiene
rule). Text files are read by suffix; the fuzz corpus and crash reproducers
(BYTE_SCANNED_DIRS) are read as raw bytes whatever their name.

Generic, textbook or fictional diagnostic examples are fine — a DID, a tester
address, a field name. What is never allowed in this repo's history is
something that ties an example to one real vehicle or ECU: a real vehicle
model name, a real factory database's tool/vendor name, or an absolute path
into a sibling repo that holds real reverse-engineered data. That real data
lives outside this repo, in the consuming project's own repository.

Run via `script/check.sh`, or directly:
    script/check_no_private_data.py
"""

from __future__ import annotations

from pathlib import Path
import re
import subprocess
import sys

REPO_ROOT = Path(__file__).resolve().parent.parent
SELF = Path(__file__).resolve()

# Each pattern is (regex, human reason). Case-insensitive. Keep this list of
# *identity* markers, not generic protocol values (DIDs, tester addresses) —
# those are legitimately reusable in fictional examples and would false-positive.
#
# A history rewrite scrubs old commits with a literal find/replace pass over
# every blob, this file included (it is source, not just a scanner). So no
# pattern or reason below may spell one of its own trigger phrases out as a
# contiguous run of characters: that same rewrite would blind-replace it right
# here and corrupt either the regex or the human-readable text. Where a regex
# needs to detect a contiguous word in *other* files, an empty non-capturing
# group `(?:)` is spliced into the middle of it — a true zero-width no-op that
# changes nothing about what the pattern matches, but breaks the literal byte
# run in this file's own source.
PATTERNS: list[tuple[re.Pattern[str], str]] = [
    (
        re.compile(r"smart[ _-]?451", re.IGNORECASE),
        "names the real bench vehicle by manufacturer and chassis code",
    ),
    (
        re.compile(r"fort(?:)two", re.IGNORECASE),
        "names the real bench vehicle's marketing name",
    ),
    (
        re.compile(r"\bsmart[ _-]?ed\b", re.IGNORECASE),
        "names the real bench vehicle's marketing name, chassis code omitted",
    ),
    (
        re.compile(r"\bdaim(?:)ler\b", re.IGNORECASE),
        "names the real vehicle's manufacturer",
    ),
    (
        re.compile(r"mcc[-_ ]?smart", re.IGNORECASE),
        "names the real vehicle's manufacturing entity",
    ),
    (
        re.compile(r"\bov(?:)ms\b", re.IGNORECASE),
        "names a real reverse-engineering project tied to the bench vehicle",
    ),
    (
        re.compile(r"ed_(?:)bmsdiag", re.IGNORECASE),
        "names a real reverse-engineering project tied to the bench vehicle",
    ),
    (
        re.compile(r"cbf.convert", re.IGNORECASE),
        "names the private factory-database conversion tool by name",
    ),
    (
        re.compile(r"/dev/repos/(cbf.convert|smart.diag)\b"),
        "hardcodes an absolute path into a sibling private repo",
    ),
    (
        re.compile(r"(?<!private/)catalogs/bms(?:)-live\."),
        "references the real compiled bench catalog at a PUBLIC path",
    ),
    (
        re.compile(r"\bPNHV(?:)_"),
        "names real CAN signal identifiers from the bench vehicle's factory DBC",
    ),
    (
        re.compile(r"smart.ev.battery.rig", re.IGNORECASE),
        "names a real sibling simulator project tied to the bench vehicle",
    ),
]

# Extensions worth scanning as text; skip binaries entirely.
TEXT_SUFFIXES = {
    ".py",
    ".md",
    ".mdx",
    ".yaml",
    ".yml",
    ".h",
    ".hpp",
    ".cpp",
    ".cc",
    ".json",
    ".txt",
    ".sh",
    ".cfg",
    ".ini",
    ".toml",
    ".service",
    ".timer",
}


# Trees scanned whatever their extension: fuzz seeds and crash reproducers have none and are
# raw bytes, yet a reproducer copied from a CI artifact can carry text from anywhere. Read as
# bytes and decoded as Latin-1 (every byte maps to one character), so an ASCII marker is found
# even between non-UTF-8 bytes, and a binary file is never skipped.
BYTE_SCANNED_DIRS = ("tests/host/fuzz/corpus/", "tests/host/fuzz/crashes/")


def scan_as_bytes(rel: Path) -> bool:
    """Whether `rel` (repo-relative) is read as raw bytes regardless of its suffix."""
    return rel.as_posix().startswith(BYTE_SCANNED_DIRS)


def file_text(path: Path, rel: Path) -> str | None:
    """The text to scan, or None for a file this gate does not read."""
    if scan_as_bytes(rel):
        try:
            return path.read_bytes().decode("latin-1")
        except OSError:
            return None
    if path.suffix.lower() not in TEXT_SUFFIXES:
        return None
    try:
        return path.read_text(encoding="utf-8")
    except (UnicodeDecodeError, OSError):
        return None


def scan(paths: list[Path], root: Path | None = None) -> list[str]:
    """Violations in `paths`, each reported as `rel:line: reason`; `root` defaults to REPO_ROOT."""
    root = REPO_ROOT if root is None else root
    violations: list[str] = []
    for path in paths:
        if path == SELF or not path.is_file():
            continue
        rel = path.relative_to(root)
        text = file_text(path, rel)
        if text is None:
            continue
        for lineno, line in enumerate(text.splitlines(), start=1):
            for pattern, reason in PATTERNS:
                if pattern.search(line):
                    violations.append(f"{rel}:{lineno}: {reason}\n    {line.strip()}")
    return violations


def tracked_files() -> list[Path]:
    """Include new documentation before it is staged, matching the lint gate scope."""
    out = subprocess.run(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard"],
        cwd=REPO_ROOT,
        capture_output=True,
        text=True,
        check=True,
    )
    return [REPO_ROOT / line for line in out.stdout.splitlines() if line]


def main() -> int:
    files = tracked_files()
    violations = scan(files)
    if violations:
        print(
            "Real/private diagnostic data found in repository files (docs/CONVENTIONS.md):\n"
        )
        print("\n".join(violations))
        print(
            "\nMove real data into the consuming project's repository, or use a "
            "fictional example instead (see the mini fixture in tests/uds/fixtures/)."
        )
        return 1

    print(f"OK: no private-data markers in {len(files)} repository files.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
