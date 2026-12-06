"""docs/ARCHITECTURE.md stays linked and its TX gate matrix stays complete.

The TX matrix is safety-relevant (it lists every path that can put a bit on a
CAN or LIN wire). A new action must land in the doc in the same PR, either as
a TX row or in the "actions that do not transmit" list.
"""

from __future__ import annotations

from importlib import import_module
from pathlib import Path
import re

from esphome import automation
from script import check_docs

ROOT = Path(__file__).resolve().parents[2]
DOC = ROOT / "docs" / "ARCHITECTURE.md"
COMPONENTS = tuple(
    sorted(p.parent.name for p in (ROOT / "components").glob("*/__init__.py"))
)
# `uds.h`, `isotp.cpp` and friends are files, not actions.
FILE_SUFFIXES = {"h", "c", "cpp", "py", "md", "mdx", "yaml", "json"}
ACTION = re.compile(rf"`((?:{'|'.join(COMPONENTS)})\.[a-z_]+)`")
ROW = re.compile(r"^\| \([a-z]\) \|.*$", re.MULTILINE)


def registered_actions() -> set[str]:
    """Every action an ESPCars module registers with esphome."""
    for module in check_docs.component_modules():
        import_module(module)
    prefixes = tuple(f"esphome.components.{c}" for c in COMPONENTS)
    return {
        name
        for name, entry in automation.ACTION_REGISTRY.items()
        if entry.fun.__module__.startswith(prefixes)
    }


def action_names(text: str) -> set[str]:
    return {
        name
        for name in ACTION.findall(text)
        if name.rsplit(".", 1)[1] not in FILE_SUFFIXES
    }


def section(text: str, heading: str) -> str:
    """The body of a `## heading` section, up to the next `## ` heading."""
    match = re.search(
        rf"^## {re.escape(heading)}\n(.*?)(?=^## |\Z)", text, re.MULTILINE | re.DOTALL
    )
    assert match, f"ARCHITECTURE.md has no '## {heading}' section"
    return match.group(1)


def uncovered(text: str, actions: set[str]) -> list[str]:
    matrix = section(text, "TX gate matrix")
    quiet = re.search(
        r"^### Actions that do not transmit\n(.*?)(?=^#{2,3} |\Z)",
        matrix,
        re.MULTILINE | re.DOTALL,
    )
    assert quiet, "the TX gate matrix needs an 'Actions that do not transmit' list"
    tx_rows = action_names("\n".join(ROW.findall(matrix)))
    silent = action_names(quiet.group(1))
    both = sorted(silent & tx_rows)
    assert not both, f"actions listed both as TX and as not transmitting: {both}"
    return sorted(actions - tx_rows - silent)


def test_architecture_doc_linked_from_claude_md():
    assert DOC.is_file(), "docs/ARCHITECTURE.md is missing"
    claude = (ROOT / "CLAUDE.md").read_text(encoding="utf-8")
    assert "](docs/ARCHITECTURE.md)" in claude, "CLAUDE.md does not link the doc"
    text = DOC.read_text(encoding="utf-8")
    anchor = r"as-is state at commit `[0-9a-f]{7,40}`|line cites refer to the tree at the merge\s+of [^()]*\(#\d+\)"
    assert re.search(anchor, text), (
        "the doc must state the commit or merge its line cites refer to"
    )


def test_tx_matrix_covers_every_action():
    actions = registered_actions()
    assert actions, "no ESPCars action registered; the import path is broken"
    text = DOC.read_text(encoding="utf-8")
    missing = uncovered(text, actions)
    assert not missing, (
        "actions missing from the TX gate matrix: add each to a TX row or to "
        f"'Actions that do not transmit': {missing}"
    )
    unknown = sorted(action_names(text) - actions)
    assert not unknown, f"ARCHITECTURE.md names unregistered actions: {unknown}"


def test_prose_mention_does_not_cover_an_action():
    text = DOC.read_text(encoding="utf-8")
    without_g = re.sub(r"^\| \(g\) \|.*\n", "", text, flags=re.MULTILINE)
    assert "isotp.send" in uncovered(without_g, registered_actions())
