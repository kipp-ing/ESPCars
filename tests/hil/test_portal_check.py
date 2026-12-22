"""Grading of script/hil/portal_check.py over synthetic evidence, and its image's TX safety."""

import copy
import hashlib
import json
from pathlib import Path
import re
import runpy

import pytest

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "script/hil/portal_check.py"
with pytest.MonkeyPatch.context() as patch:
    patch.syspath_prepend(str(SCRIPT.parent))
    PC = runpy.run_path(str(SCRIPT))


def exchange(row, name):
    status, code, unchanged = PC["EXPECT"][row][name]
    before = {
        "seq": 5,
        "presses": 1,
        "logging": False,
        "mode": "idle",
        "interval": 5,
    }
    after = dict(before)
    if not unchanged:
        after["seq"] = 6
        if effect := PC["EFFECT"].get((row, name)):
            field, value = effect
            after[field] = before[field] + 1 if field == "presses" else value
    stale = name in ("same", "evicted", "expired")
    headers = {}
    if status == 401:
        headers["www-authenticate"] = "Digest realm=x" + (
            ", stale=TRUE" if stale else ""
        )
    reply = {
        "status": status,
        "headers": headers,
        "body": json.dumps({"result": {"why": {"code": code}, "value": None}}),
        "before": before,
        "after": after,
    }
    if row == "refusals":
        reply["recorded"] = {"state": "refused", "why": {"code": code}}
    if name == "expired":
        reply["granted"] = 202
    return reply


@pytest.mark.parametrize(
    ("row", "name"),
    [(row, name) for row, names in PC["EXPECT"].items() for name in names],
)
def test_exchange_grading(row, name):
    reply = exchange(row, name)
    assert PC["grade_exchange"](row, name, reply) == []
    wrong = copy.deepcopy(reply)
    wrong["status"] = 500
    assert PC["grade_exchange"](row, name, wrong)
    moved = copy.deepcopy(reply)
    moved["after"]["presses"] += 1
    assert PC["grade_exchange"](row, name, moved)


def step(state, seq, why=None):
    return {
        "status": 202,
        "seq": seq,
        "node": {"state": state, "why": why},
        "problems": [],
    }


def test_limit_and_switch_off():
    evidence = {
        "value": "level",
        "level": "warn",
        "reading": 70,
        "bound": {"above": 50},
    }
    limit = {
        "ok": step("ok", 1),
        "crossed": step("degraded", 2, {"code": "limit", "evidence": evidence}),
        "back": step("ok", 3),
    }
    assert not PC["grade_limit"](limit)[0]
    limit["crossed"]["seq"] = 1
    assert PC["grade_limit"](limit)[0]
    why = {"code": "switched_off", "evidence": {"action": "vehicle.device/monitor"}}
    off = {
        "ok": step("ok", 1),
        "off": step("absent", 2, why),
        "back": step("ok", 3),
    }
    assert not PC["grade_switch_off"](off)[0]
    off["off"]["node"] = {"state": "ok", "why": None}
    assert PC["grade_switch_off"](off)[0]


def test_heap_allows_one_kilobyte():
    def data(after):
        return {
            "before": [[1, 10, 200000, 100000]] * 3,
            "after": [[1, 20, 200000, after]] * 3,
            "failed_requests": 0,
        }

    assert not PC["grade_heap"](data(100000 - 1024))[0]
    assert PC["grade_heap"](data(100000 - 1025))[0]


def test_restart_must_be_one_software_boot():
    data = {
        "after": [],
        "pressed": 202,
        "old_up": 500000,
        "statuses": [202, 0],
        "samples": [[3, 2000, 1, 1], [3, 4000, 1, 1], [3, 6000, 1, 1]],
    }
    assert not PC["grade_restart_load"](data)[0]
    looping = dict(data, samples=data["samples"] + [[3, 2000, 1, 1]])
    assert PC["grade_restart_load"](looping)[0]
    panicked = dict(data, samples=[[4, *s[1:]] for s in data["samples"]])
    assert PC["grade_restart_load"](panicked)[0]


def test_stack_floor_and_panic():
    good = {"marks": [["state", 1500], ["action", 1024]], "panics": []}
    assert not PC["grade_stack"](good)[0]
    assert PC["grade_stack"](dict(good, marks=[["state", 1023], ["action", 2000]]))[0]
    assert PC["grade_stack"](dict(good, panics=["Guru Meditation Error"]))[0]


def test_parallel_statuses():
    data = {
        "replies": [[202, ""], [503, ""], [409, '{"error":"busy"}'], [0, ""]],
        "polls": 3,
        "problems": [],
        "after": [],
    }
    assert not PC["grade_parallel"](data)[0]
    for bad in ([500, ""], [503, "text"]):
        assert PC["grade_parallel"](dict(data, replies=data["replies"] + [bad]))[0]


def test_body_bleed():
    def pair(key, value):
        body = json.dumps({"key": key, "result": {"value": value}})
        return {
            "action": "interval",
            "sent": 7,
            "reply": {"status": 202, "body": body},
        }

    assert not PC["grade_body_bleed"]({"pairs": [pair("interval", 7)]})[0]
    assert PC["grade_body_bleed"]({"pairs": [pair("interval", 8)]})[0]


def test_a_missing_row_never_passes(tmp_path):
    results = PC["grade"]({"rows": {}})
    assert set(results) == set(PC["GRADERS"]) | set(PC["EXPECT"])
    assert not any(r["ok"] for r in results.values())
    path = tmp_path / "capture.json"
    path.write_text('{"rows": {}}', encoding="utf-8")
    assert PC["main"](["--grade", str(path)]) == 1


def test_digest_matches_rfc_7616():
    challenge = 'Digest realm="r", qop="auth", nonce="n", opaque="o"'
    header = PC["digest"](challenge, "/a", 2)
    cnonce = re.search(r'cnonce="(\w+)"', header)[1]

    def md5(text):
        return hashlib.md5(text.encode()).hexdigest()

    want = md5(f"{md5('demo:r:demo-pass')}:n:00000002:{cnonce}:auth:{md5('POST:/a')}")
    assert f'response="{want}"' in header
    assert "nc=00000002" in header


def test_image_cannot_transmit_on_a_bus():
    text = (REPO / PC["IMAGE"]).read_text(encoding="utf-8")
    common = (REPO / "tests/hil/yellow_common.yaml").read_text(encoding="utf-8")
    for component in ("can_gateway", "canbus", "isotp", "uds", "ccp", "linbus", "uart"):
        assert not re.search(rf"^{component}:", text + common, re.MULTILINE), component
    assert len(PC["LONG_OPTION"].encode()) == 63
    assert PC["LONG_OPTION"] in text
    for segment in PC["LONGEST"].split("."):
        assert f"segment: {segment}" in text
