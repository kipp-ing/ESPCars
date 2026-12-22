"""Run the page's actual action functions with deterministic fetches and timers in Node."""

from __future__ import annotations

import json
import shutil
import subprocess

import pytest

from .common import COMPONENT
from .test_page_core import _core

NODE = shutil.which("node")
pytestmark = pytest.mark.skipif(not NODE, reason="node not installed")


def _run(scenario: str) -> dict:
    page = (COMPONENT / "index.html").read_text()
    actions = page[page.index("function send(") : page.index("function holdStart(")]
    poll = page[
        page.index("function poll()") : page.index('addEventListener("hashchange"')
    ]
    feedback = page[page.index("function fbHtml(") : page.index("function ctlHtml(")]
    html_helpers = "\n".join(
        line
        for line in page.splitlines()
        if line.startswith(("function esc(", "function E(", "function tag("))
    )
    js = (
        _core()
        + "\n"
        + actions
        + poll
        + feedback
        + html_helpers
        + r"""
const assert = require("node:assert/strict");
var C = globalThis.PortalCore, L = C.texts(false), timers = [], posts = [], events = [], clock = 0, feedback = "";
var isObj = C.isObj;
var tree = {id:"demo", actions:[
  {key:"first", label:"First", path:"/first"},
  {key:"second", label:"Second", path:"/second"},
  {key:"main", label:"Main", path:"/main"}
], children:[]};
var app = {tree:tree, pend:{}, said:true, busy:0, fetchedAt:0, seq:7, link:"ok"};
var REFRESH_MS = 30000;
Date.now = () => clock + 10000;
function render() { feedback = fbHtml({ref:"demo/main", a:tree.actions[2]}); }
var pollState = poll;
poll = function () {};
function take(b) { if (b) app.tree = b.tree; }
function fill(s, o) { return C.fill(s, o); }
function wtxt(w) { return w && w.code || ""; }
function setTimeout(fn, ms) { var t = {fn:fn, at:clock + ms}; timers.push(t); timers.sort((a,b) => a.at-b.at); return t; }
function clearTimeout(t) { timers = timers.filter(x => x !== t); }
function state(result) {
  var b = JSON.parse(JSON.stringify({tree:tree}));
  b.tree.actions.forEach(a => { a.result = result; });
  return b;
}
function response(b, ok=true, status=200) {
  return Promise.resolve({ok:ok, status:status, json:() => Promise.resolve(b)});
}
async function flush() { for (var i=0; i<30; i++) await Promise.resolve(); }
async function tick() {
  assert.ok(timers.length, "expected another completion poll or timeout");
  var t = timers.shift(); clock = t.at; t.fn(); await flush();
}
var scenario = SCENARIO, late, gets = 0;
var signal, answer;
var fetch = (path, opts) => {
  if (opts && opts.method === "POST" && scenario.startsWith("unanswered")) {
    posts.push(path); signal = opts.signal;
    return new Promise((resolve, reject) => {
      answer = resolve;
      if (signal) signal.addEventListener("abort", () => reject(new Error("aborted")));
    });
  }
  if (opts && opts.method === "POST") {
    posts.push(path); events.push(path);
    if ((scenario === "post503" && posts.length <= 2) || (scenario === "post503stuck"))
      return response({}, false, 503);
    return response({}, scenario !== "post500", scenario === "post500" ? 500 : 202);
  }
  gets++;
  if (scenario === "retry" || scenario === "background") {
    return gets <= 2 ? response({}, false, 503) : response(state({state:"accepted"}));
  }
  if (scenario === "post503") return response(state({state:"accepted"}));
  if (scenario === "network") return Promise.reject(new Error("offline"));
  if (scenario === "http") return response(state({state:"accepted"}), false, 503);
  if (scenario === "json") return Promise.resolve({ok:true, json:() => Promise.reject(new Error("bad JSON"))});
  if (scenario === "hung") return new Promise(() => {});
  if (scenario === "late") return new Promise(resolve => { late = resolve; });
  if (scenario === "missing") return response(state(null));
  if (scenario === "refused") return response(state({state:"refused", why:{code:"disabled"}}));
  if (scenario === "unexpected") return response(state({state:"other"}));
  return response(state({state:"running"}));
};
(async () => {
  if (scenario === "background") {
    pollState();
    await flush();
    for (var i = 0; i < 2; i++) {
      assert.equal(app.link, "ok");
      await tick();
    }
    assert.equal(gets, 3);
    assert.equal(app.link, "ok");
    assert.equal(app.busy, 0);
    process.stdout.write("{}");
    return;
  }
  if (scenario.startsWith("unanswered")) {
    var preset = scenario === "unanswered_preset";
    doAction({ref:"demo/main", a:tree.actions[2], h:preset ? {before:[{action:"demo/first", value:true}]} : {}});
    await flush();
    clock = 20000; render();  // past the 8 s expiry of an answered action's chip
    assert.match(feedback, /tag run/, "still shown as running while the POST is open");
    clock = 0;
    for (var i=0; i<5 && app.pend["demo/main"].s === "running"; i++) await tick();
    assert.ok(clock > 0 && clock <= 60000, "bounded: " + clock);
    var shown = JSON.stringify(app.pend["demo/main"]), before = feedback;
    assert.ok(app.pend["demo/main"].s !== "running");
    assert.match(app.pend["demo/main"].t, /No answer in time/);
    assert.equal(app.pend["demo/main"].s, "unknown", "not claimed as refused");
    if (preset) assert.match(app.pend["demo/main"].t, /^First \(/, "names the preset");
    assert.ok(feedback.includes(app.pend["demo/main"].t));
    assert.ok(signal && signal.aborted, "the request is given up, a later login cannot replay it");
    answer({ok:true, status:202, json:() => Promise.resolve({})});
    await flush();
    while (timers.length) await tick();
    assert.equal(JSON.stringify(app.pend["demo/main"]), shown, "a late answer flips nothing");
    assert.equal(feedback, before);
    assert.deepEqual(posts, [preset ? "/first" : "/main"], "never sent again, main not sent");
    process.stdout.write("{}");
    return;
  }
  doAction({ref:"demo/main", a:tree.actions[2], h:{before:[
    {action:"demo/first", value:true}, {action:"demo/second", value:2}
  ]}});
  await flush();
  if (scenario === "post503") {
    // A sample-timeout 503 recorded nothing: the same POST is sent again until the device takes it.
    for (var i=0; i<10 && posts.length<5; i++) await tick();
    assert.deepEqual(posts, ["/first", "/first", "/first", "/second", "/main"]);
  } else if (scenario === "post503stuck" || scenario === "post500") {
    for (var i=0; i<10 && app.pend["demo/main"].s === "running"; i++) await tick();
    assert.deepEqual(posts, Array(scenario === "post500" ? 1 : 4).fill("/first"), "retries are bounded, 503 only");
    assert.equal(app.pend["demo/main"].s, "refused");
  } else if (scenario === "ordered") {
    assert.deepEqual(posts, ["/first"]);
    fetch = (path, opts) => {
      if (opts && opts.method === "POST") {
        posts.push(path); events.push(path); return response({}, true, 202);
      }
      events.push("complete:" + posts.at(-1));
      return response(state({state:"accepted"}));
    };
    for (var i=0; i<5 && posts.length<3; i++) await tick();
    assert.deepEqual(events, ["/first", "complete:/first", "/second", "complete:/second", "/main"]);
  } else if (scenario === "retry") {
    assert.deepEqual(posts, ["/first"]);
    for (var attempt=0; attempt<4 && posts.length<3; attempt++) await tick();
    assert.deepEqual(posts, ["/first", "/second", "/main"]);
  } else {
    for (var i=0; i<50 && timers.length && posts.length === 1 && app.pend["demo/main"].s === "running"; i++) await tick();
    assert.deepEqual(posts, ["/first"], "a failed prerequisite must abort all dependent POSTs");
    assert.equal(app.pend["demo/main"].s, "refused");
    if (scenario === "http") assert.equal(gets, 4, "HTTP 503 retries are bounded");
    assert.match(app.pend["demo/main"].t, /Preset refused: First \(.+\)/);
    assert.match(feedback, /role="status"/);
    assert.ok(feedback.includes(app.pend["demo/main"].t), "the error is rendered next to the control");
    if (scenario === "late") {
      late({ok:true, json:() => Promise.resolve(state({state:"accepted"}))});
      await flush();
      assert.deepEqual(posts, ["/first"], "a late completion cannot resume an aborted sequence");
      assert.equal(app.pend["demo/main"].s, "refused");
    }
  }
  process.stdout.write(JSON.stringify({posts:posts, pending:app.pend["demo/main"]}));
})().catch(e => { console.error(e); process.exitCode=1; });
"""
    )
    js = js.replace("SCENARIO", json.dumps(scenario))
    result = subprocess.run(
        [NODE, "-e", js], capture_output=True, text=True, timeout=30, check=False
    )
    assert result.returncode == 0, result.stderr
    return json.loads(result.stdout)


@pytest.mark.parametrize(
    "scenario",
    [
        "network",
        "http",
        "json",
        "hung",
        "late",
        "missing",
        "refused",
        "unexpected",
        "timeout",
    ],
)
def test_failed_prerequisite_aborts_main_action_with_visible_error(
    scenario: str,
) -> None:
    _run(scenario)


def test_prerequisites_complete_in_order_before_main_action() -> None:
    _run("ordered")


def test_transient_503_retries_without_resending_actions() -> None:
    _run("retry")


def test_background_poll_keeps_link_ok_during_503_retries() -> None:
    _run("background")


@pytest.mark.parametrize("scenario", ["post503", "post503stuck", "post500"])
def test_action_post_retries_only_on_503_and_is_bounded(scenario: str) -> None:
    _run(scenario)


@pytest.mark.parametrize("scenario", ["unanswered", "unanswered_preset"])
def test_unanswered_action_post_ends_in_an_error_and_is_not_resent(
    scenario: str,
) -> None:
    _run(scenario)
