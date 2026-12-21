"""Codegen checks via ``esphome compile --only-generate`` (seconds, no toolchain).

PS-M1-05 (root label reaches the firmware), PS-M1-10 (web_asset bytes), PS-M2-03 (port),
PS-M2-04 (auth defines), PS-M3-02 (no action storage without actions), sizing defines of 4.8,
``served_by.components`` / ``owns`` arrays of 4.2.
"""

from __future__ import annotations

from contextlib import suppress
import gzip
from pathlib import Path
import re

import pytest

from .common import (
    AUTH,
    COMPONENT,
    action_entry,
    generate,
    portal,
    portal_yaml,
    series_entry,
    tree_node,
    value_entry,
)


def _gen(tmp_path: Path, cfg=None, **kw):
    gen = generate(tmp_path, portal_yaml(cfg, **kw))
    assert gen.returncode == 0, gen.output
    return gen


def _define(defines_h: str, name: str):
    return re.search(rf"^#define {name}(?: (\S+))?\s*$", defines_h, re.MULTILINE)


def _byte_arrays(cpp: str) -> list[bytes]:
    out = []
    for m in re.finditer(r"\{((?:\s*(?:0x[0-9a-fA-F]+|\d+)\s*,?)+)\}", cpp):
        nums = re.findall(r"0x[0-9a-fA-F]+|\d+", m.group(1))
        if len(nums) >= 16:
            with suppress(ValueError):
                out.append(bytes(int(n, 0) for n in nums))
    return out


def _strip_byte_arrays(cpp: str) -> str:
    """main_cpp with every byte-array literal _byte_arrays() would return blanked."""

    def blank(m: re.Match) -> str:
        return (
            "{}"
            if len(re.findall(r"0x[0-9a-fA-F]+|\d+", m.group(1))) >= 16
            else m.group(0)
        )

    return re.sub(r"\{((?:\s*(?:0x[0-9a-fA-F]+|\d+)\s*,?)+)\}", blank, cpp)


SIZING_TREE = [
    tree_node(
        segment="a",
        values=[value_entry(key="v1"), value_entry(key="v2", sensor="b_sensor")],
        series=series_entry(),
        actions=[action_entry("switch"), action_entry("button")],
        children=[
            tree_node(
                segment="b",
                values=[value_entry(key="v3")],
                actions=[action_entry("select")],
            ),
            tree_node(segment="c", series=series_entry(key="more")),
        ],
    )
]


def test_feature_and_sizing_defines(tmp_path: Path) -> None:
    """PS-M2-04 / 4.8: USE_PORTAL and PORTAL_MAX_* (nodes+root, values, actions), PORTAL_TEXT_MAX."""
    gen = _gen(tmp_path, portal(tree=SIZING_TREE, auth=AUTH, text_max=64), extra="")
    d = gen.defines_h
    assert _define(d, "USE_PORTAL")
    expect = {
        "PORTAL_MAX_NODES": 4,  # a, b, c + synthetic root
        "PORTAL_MAX_VALUES": 3,
        "PORTAL_MAX_ACTIONS": 3,
        "PORTAL_TEXT_MAX": 64,
    }
    for name, value in expect.items():
        m = _define(d, name)
        assert m and m.group(1) == str(value), f"{name}: {m and m.group(0)}\n{d}"


def test_tree_tables_are_constant_and_entity_bindings_are_runtime(
    tmp_path: Path,
) -> None:
    cpp = _gen(tmp_path, portal(tree=SIZING_TREE, auth=AUTH), extra="").main_cpp
    expected = {
        "series": "SeriesDef",
        "nodes": "NodeDef",
        "values": "ValueDef",
        "actions": "ActionDef",
    }
    for suffix, typ in expected.items():
        table = re.search(
            rf"static const (?:esphome::)?portal::core::{typ} ui_{suffix}\[\] = \{{.*?\n  \}};",
            cpp,
            re.DOTALL,
        )
        assert table, suffix
        assert not any(
            entity in table.group(0)
            for entity in (
                "vcc_measured_sensor",
                "b_sensor",
                "demo_switch",
                "demo_select",
            )
        )
    assert cpp.index("ui_series[]") < cpp.index("ui_nodes[]")
    assert ".series = &ui_series[0]" in cpp
    assert ".series = &ui_series[1]" in cpp
    assert ".kind = portal::core::ReadingKind::READING_KIND_NUMBER" in cpp
    assert ".control = portal::core::Control::CONTROL_SELECT" in cpp
    assert "ui->set_value_entity(1, static_cast<sensor::Sensor *>(b_sensor));" in cpp
    assert (
        "ui->set_action_entity(2, static_cast<select::Select *>(demo_select));" in cpp
    )
    assert "ui->set_nodes(ui_nodes, 4);" in cpp
    assert "ui->set_values(ui_values, 3);" in cpp
    assert "ui->set_actions(ui_actions, 3);" in cpp


def test_sizing_defines_are_at_least_one(tmp_path: Path) -> None:
    """4.8: empty trees keep a one-entry value/action capacity and need no text pool."""
    gen = _gen(tmp_path, portal(tree=[tree_node(segment="only")]))
    d = gen.defines_h
    assert _define(d, "PORTAL_MAX_NODES").group(1) == "2"
    assert _define(d, "PORTAL_TEXT_VALUES").group(1) == "0"
    for name in (
        "PORTAL_MAX_VALUES",
        "PORTAL_MAX_ACTIONS",
        "PORTAL_TEXT_MAX",
    ):
        m = _define(d, name)
        assert m and int(m.group(1)) >= 1, f"{name}: {m and m.group(0)}"
        if name != "PORTAL_TEXT_MAX":
            assert m.group(1) == "1"


def test_text_slots_are_dense_across_nodes(tmp_path: Path) -> None:
    tree = [
        tree_node(
            segment="a",
            values=[
                value_entry(key="number"),
                value_entry(key="first", sensor=None, text_sensor="state_text"),
            ],
        ),
        tree_node(
            segment="b",
            values=[
                value_entry(key="flag", sensor=None, binary_sensor="link_up"),
                value_entry(key="second", sensor=None, text_sensor="state_text"),
            ],
        ),
    ]
    gen = _gen(tmp_path, portal(tree=tree))
    assert _define(gen.defines_h, "PORTAL_MAX_VALUES").group(1) == "4"
    assert _define(gen.defines_h, "PORTAL_TEXT_VALUES").group(1) == "2"
    for key, slot in (("first", 0), ("second", 1)):
        row = re.search(rf'\.key = "{key}",\n([^}}]*)', gen.main_cpp)
        assert row
        assert ".kind = portal::core::ReadingKind::READING_KIND_TEXT," in row.group(1)
        assert f".text_slot = {slot}," in row.group(1)


def test_auth_emits_both_webserver_auth_defines(tmp_path: Path) -> None:
    """PS-M2-04: auth: -> USE_WEBSERVER_AUTH and USE_WEBSERVER_AUTH_DIGEST."""
    d = _gen(tmp_path, portal(auth=AUTH)).defines_h
    assert _define(d, "USE_WEBSERVER_AUTH")
    assert _define(d, "USE_WEBSERVER_AUTH_DIGEST")


def test_no_auth_means_no_auth_defines(tmp_path: Path) -> None:
    """PS-M2-04 (v1.1): no `auth:` emits neither define."""
    d = _gen(tmp_path, portal()).defines_h
    assert not _define(d, "USE_WEBSERVER_AUTH")
    assert not _define(d, "USE_WEBSERVER_AUTH_DIGEST")


def test_actions_without_auth_fail_with_migration_error(tmp_path: Path) -> None:
    """#188 D10: validation stops generation and explains how to add credentials."""
    tree = [tree_node(segment="dev", actions=[action_entry("switch")])]
    gen = generate(tmp_path, portal_yaml(portal(tree=tree)))
    assert gen.returncode != 0, gen.output
    assert "auth" in gen.output and "password" in gen.output


def test_actions_with_auth_generate_without_that_warning(tmp_path: Path) -> None:
    """PS-M2-04 (v1.1)."""
    tree = [tree_node(segment="dev", actions=[action_entry("switch")])]
    gen = generate(tmp_path, portal_yaml(portal(tree=tree, auth=AUTH)))
    assert gen.returncode == 0, gen.output
    assert "reachable without a login" not in gen.output


def test_no_actions_no_warning(tmp_path: Path) -> None:
    """PS-M2-04 (v1.1)."""
    gen = generate(tmp_path, portal_yaml(portal()))
    assert gen.returncode == 0 and "reachable without a login" not in gen.output


def test_port_reaches_web_server_base(tmp_path: Path) -> None:
    """PS-M2-03: `port:` is applied to web_server_base's port."""
    cpp = _gen(tmp_path, portal(port=8080)).main_cpp
    assert re.search(r"set_port\(\s*8080\s*\)", cpp), "set_port(8080) not emitted"


def test_default_port_is_80(tmp_path: Path) -> None:
    """PS-M2-03."""
    cpp = _gen(tmp_path, portal()).main_cpp
    assert re.search(r"set_port\(\s*80\s*\)", cpp)


def test_web_server_base_is_loaded_and_web_server_is_not(tmp_path: Path) -> None:
    """PS-M2-01 / 4.8: the portal auto-loads web_server_base; the generated code has no own httpd."""
    gen = _gen(tmp_path, portal())
    assert "web_server_base" in gen.main_cpp
    assert "httpd_start" not in gen.main_cpp
    assert "web_server::" not in gen.main_cpp
    assert not _define(gen.defines_h, "USE_WEB_SERVER")


def test_root_label_reaches_the_firmware(tmp_path: Path) -> None:
    """PS-M1-05: default 'Vehicle' and an override both appear in the generated code."""
    assert '"Vehicle"' in _gen(tmp_path, portal()).main_cpp
    other = tmp_path / "other"
    other.mkdir()
    assert '"Demo car"' in _gen(other, portal(root_label="Demo car")).main_cpp


def test_default_asset_is_the_gzip_of_index_html(tmp_path: Path) -> None:
    """PS-M1-10 / PS-M1-11 / PS-M6-04: embedded bytes are `gzip -9`, mtime 0, of
    components/portal/index.html with the UI hints injected (a no-op without the token)."""
    from esphome.components.portal import inject_ui

    hints = {"lang": "en", "tabs": [], "values": {}, "actions": {}, "borrow": {}}
    page = inject_ui((COMPONENT / "index.html").read_bytes(), hints)
    expected = gzip.compress(page, compresslevel=9, mtime=0)
    arrays = _byte_arrays(_gen(tmp_path, portal()).main_cpp)
    assert expected in arrays, (
        "gzip(index.html) not found among the generated byte arrays"
    )


def test_web_asset_replaces_the_embedded_bytes(tmp_path: Path) -> None:
    """PS-M1-10: the gzip of the given file is embedded and the built-in page is not."""
    page = b"<!doctype html><title>custom</title>" + b"<p>fictional custom page</p>" * 8
    (tmp_path / "my_page.html").write_bytes(page)
    gen = generate(tmp_path, portal_yaml(portal(web_asset="my_page.html")))
    assert gen.returncode == 0, gen.output
    arrays = _byte_arrays(gen.main_cpp)
    assert gzip.compress(page, compresslevel=9, mtime=0) in arrays
    assert (
        gzip.compress((COMPONENT / "index.html").read_bytes(), compresslevel=9, mtime=0)
        not in arrays
    )


def test_served_by_components_and_owns_arrays(tmp_path: Path) -> None:
    """4.2: components = sorted top-level keys minus substitutions/packages/esphome/external_components;
    owns = the YAML list."""
    cfg = portal(
        owns=["ecu.unit", "ecu"], board="demo", node_id=10, mac="02:00:00:00:00:01"
    )
    cpp = _gen(tmp_path, cfg).main_cpp
    lists = [
        re.findall(r'"([^"]*)"', m.group(1)) for m in re.finditer(r"\{([^{}]*)\}", cpp)
    ]
    owns = [x for x in lists if x == ["ecu.unit", "ecu"]]
    assert owns, "owns array not emitted verbatim"
    comps = [x for x in lists if "portal" in x and "sensor" in x]
    assert comps, "components array not found"
    got = comps[0]
    assert got == sorted(got)
    for excluded in ("substitutions", "packages", "esphome", "external_components"):
        assert excluded not in got
    for present in (
        "portal",
        "sensor",
        "wifi",
        "logger",
        "switch",
        "button",
        "select",
        "number",
    ):
        assert present in got


@pytest.mark.parametrize("with_actions", [False, True])
def test_actions_storage_follows_declared_actions(
    tmp_path: Path, with_actions: bool
) -> None:
    """PS-M3-02: PORTAL_MAX_ACTIONS reflects the declared actions (>=1 floor), so a build without
    actions carries no per-action storage beyond the floor."""
    tree = (
        [
            tree_node(
                segment="dev", actions=[action_entry("button"), action_entry("switch")]
            )
        ]
        if with_actions
        else [tree_node(segment="dev")]
    )
    cfg = portal(tree=tree, auth=AUTH if with_actions else None)
    gen = _gen(tmp_path, cfg)
    m = _define(gen.defines_h, "PORTAL_MAX_ACTIONS")
    assert m and m.group(1) == ("2" if with_actions else "1")
    assert gen.main_cpp.count("->set_action_entity") == (2 if with_actions else 0)


def test_domains_without_entities_do_not_break_generation(tmp_path: Path) -> None:
    """4.7: control code compiles only when its domain exists (USE_SWITCH etc.); a config with
    only a button action and no other action domain must generate and compile cleanly."""
    text = portal_yaml(
        portal(
            tree=[tree_node(segment="dev", actions=[action_entry("button")])], auth=AUTH
        ),
        with_entities=False,
    )
    text = text.replace(
        "portal:\n",
        "button:\n  - platform: template\n    id: demo_button\nportal:\n",
        1,
    )
    gen = generate(tmp_path, text)
    assert gen.returncode == 0, gen.output


def test_action_calls_ignore_page_only_hints(tmp_path: Path) -> None:
    """PTL-ACT-13: main.cpp code, the embedded page aside, is identical with and without UI hints."""
    import copy
    import json

    actions = [
        action_entry(control) for control in ("switch", "button", "select", "number")
    ]
    plain = portal(tree=[tree_node(segment="dev", actions=actions)], auth=AUTH)
    hinted = copy.deepcopy(plain)
    for action in hinted["tree"][0]["actions"]:
        action.update(confirm="hold", group="Settings")
        if "switch" not in action:
            action["before"] = [{"action": "dev/act_switch", "value": True}]
    outputs = []
    for name, cfg in (("plain", plain), ("hinted", hinted)):
        root = tmp_path / name
        root.mkdir()
        cpp = _gen(root, cfg).main_cpp
        calls = re.findall(r"^.*->set_action_entity.*;$", cpp, re.MULTILINE)
        assert len(calls) == 4, cpp
        # Everything but the config echo comments and the embedded asset (bytes, length).
        code = re.sub(r"^\s*//.*\n", "", _strip_byte_arrays(cpp), flags=re.MULTILINE)
        code = re.sub(r"(set_web_asset\(\w+, )\d+\)", r"\1<len>)", code)
        outputs.append(code.replace(str(root), "<root>"))
        if name == "hinted":
            pages = [
                gzip.decompress(a) for a in _byte_arrays(cpp) if a[:2] == b"\x1f\x8b"
            ]
            assert len(pages) == 1
            assert b'"confirm":"hold"' in pages[0]
            assert b'"before":' in pages[0]
            assert json.dumps("Settings").encode() in pages[0]
    assert outputs[0] == outputs[1]


def test_minimal_compile_fixture_has_no_captive_portal(tmp_path: Path) -> None:
    """PTL-AP-1: the actual minimal CI fixture emits no captive portal define."""
    from .common import BUILD_DIR, full_yaml

    gen = generate(
        tmp_path,
        full_yaml(
            f"logger: {{}}\npackages:\n  portal: !include {BUILD_DIR / 'test-minimal.esp32-c6-idf.yaml'}\n"
        ),
    )
    assert gen.returncode == 0, gen.output
    assert not _define(gen.defines_h, "USE_CAPTIVE_PORTAL")
    assert "captive_portal::" not in gen.main_cpp
