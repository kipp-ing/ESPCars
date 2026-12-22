#!/usr/bin/env python3
"""One portal check on Yellow running tests/hil/portal-check-yellow.yaml.

Capture drives the board over HTTP and reads its console; grading is separate and repeatable
(``--grade capture.json``). Exit 0: every row passed, 1: a row failed, 2: no evidence.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
from ipaddress import IPv4Address
import json
from pathlib import Path
import random
import re
import secrets
import statistics
import sys
import threading
import time
from urllib.parse import urlencode

import bench_lock
from sd_check import Console, Refused, wait_for

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from portal_schema import validate_envelope

IMAGE = "tests/hil/portal-check-yellow.yaml"
USER, PASSWORD = "demo", "demo-pass"  # the fictional credentials of the image
ACTIONS = "/api/v1/actions/vehicle."
STATE = "/api/v1/state"
LONGEST = (
    "vehicle.edge.deliberately_long_segment_for_the_longest_path"
    ".and_a_second_long_segment_below_it"
)
LONG_OPTION = "ä" * 31 + "x"
FOREIGN = "http://example.invalid"
FORM = "application/x-www-form-urlencoded"
NONCE_LIFETIME_S = 300
LINE = re.compile(r"portal_check.*?: ip=([\d.]+) reset=(\d+) up=(\d+) heap=(\d+)/(\d+)")
STACK = re.compile(r"HTTPD stack high-water mark after (\w+): (\d+) bytes free")
PANIC = re.compile(r"Guru Meditation|abort\(\) was called|assert failed|Stack canary")
RST_SW = 3


# ---- HTTP ------------------------------------------------------------------------------------


def digest(challenge, uri, nc, password=PASSWORD):
    fields = dict(re.findall(r'(\w+)="([^"]*)"', challenge))
    cnonce = secrets.token_hex(8)

    def md5(text):
        return hashlib.md5(text.encode()).hexdigest()

    ha1 = md5(f"{USER}:{fields['realm']}:{password}")
    response = md5(
        f"{ha1}:{fields['nonce']}:{nc:08x}:{cnonce}:auth:{md5(f'POST:{uri}')}"
    )
    return (
        f'Digest username="{USER}", realm="{fields["realm"]}", nonce="{fields["nonce"]}", '
        f'uri="{uri}", response="{response}", opaque="{fields["opaque"]}", qop=auth, '
        f'nc={nc:08x}, cnonce="{cnonce}"'
    )


class Client:
    """One keep-alive connection and one Digest nonce, as the built-in page uses them."""

    def __init__(self, host):
        self.host = host
        self.conn = None
        self.challenge = None
        self.nc = 0

    def send(self, method, path, body=None, headers=None, length=True):
        for attempt in (1, 2):
            fresh = self.conn is None
            if fresh:
                self.conn = http.client.HTTPConnection(self.host, timeout=10)
            try:
                self.conn.putrequest(method, path)
                for key, value in (headers or {}).items():
                    self.conn.putheader(key, value)
                if method == "POST" and length:
                    self.conn.putheader("Content-Length", str(len(body or b"")))
                self.conn.endheaders(body or None)
                reply = self.conn.getresponse()
                data = reply.read()
                if not length:
                    self.close()
                return {
                    "status": reply.status,
                    "headers": {k.lower(): v for k, v in reply.getheaders()},
                    "body": data.decode("utf-8", errors="replace"),
                    "magic": data[:2].hex(),
                }
            except (OSError, http.client.HTTPException) as err:
                self.close()
                # Only a reused connection the server has dropped is worth one more try.
                if fresh or attempt == 2:
                    return {
                        "status": 0,
                        "headers": {},
                        "body": type(err).__name__,
                        "magic": "",
                    }
        raise AssertionError("unreachable")

    def close(self):
        if self.conn is not None:
            self.conn.close()
        self.conn = None

    def get(self, path, headers=None):
        return self.send("GET", path, headers=headers)

    def state(self):
        reply = self.get(STATE)
        if reply["status"] != 200:
            raise Refused(f"state answered {reply['status']} {reply['body'][:80]}")
        return json.loads(reply["body"])

    def settled(self):
        time.sleep(0.6)  # template sensors publish every 200 ms
        return self.state()

    def mint(self, action="device/press"):
        reply = self.send("POST", ACTIONS + action, b"")
        challenge = reply["headers"].get("www-authenticate")
        if reply["status"] != 401 or not challenge:
            raise Refused(f"no Digest challenge: {reply['status']}")
        self.challenge, self.nc = challenge, 0
        return challenge

    def post(self, action, body=b"", ctype=None, headers=None, length=True):
        """Authenticated POST; one silent retry on a stale challenge, as a browser does."""
        uri = ACTIONS + action
        if self.challenge is None:
            self.mint(action)
        for _ in range(2):
            self.nc += 1
            sent = {**(headers or {})}
            sent["Authorization"] = digest(self.challenge, uri, self.nc)
            if ctype:
                sent["Content-Type"] = ctype
            reply = self.send("POST", uri, body, sent, length=length)
            challenge = reply["headers"].get("www-authenticate", "")
            if reply["status"] != 401 or "stale=TRUE" not in challenge:
                break
            self.challenge, self.nc = challenge, 0
        return reply

    def set(self, action, value, ascii_only=False):
        text = json.dumps({"value": value}, ensure_ascii=ascii_only)
        return self.post(action, text.encode(), "application/json")


# ---- what a state says -----------------------------------------------------------------------


def walk(node):
    yield node
    for child in node.get("children", []):
        yield from walk(child)


def node_of(state, node_id):
    tree = state["tree"]
    roots = tree if isinstance(tree, list) else [tree]
    return next(n for root in roots for n in walk(root) if n["id"] == node_id)


def action_of(state, node_id, key):
    return next(a for a in node_of(state, node_id)["actions"] if a["key"] == key)


def value_of(state, node_id, key):
    return next(v for v in node_of(state, node_id)["values"] if v["key"] == key)


def observe(state):
    """The few facts every "nothing happened" row compares."""
    device = "vehicle.device"
    return {
        "seq": state["seq"],
        "presses": value_of(state, device, "presses")["value"],
        "logging": action_of(state, device, "logging")["value"],
        "mode": action_of(state, device, "mode")["value"],
        "interval": action_of(state, device, "interval")["value"],
    }


def validity(reply):
    """Violations of one state reply, plus the switch_off consistency of its own sample."""
    if reply["status"] == 503 and not reply["body"]:
        return []
    if reply["status"] != 200:
        return [f"status {reply['status']} {reply['body'][:60]}"]
    try:
        state = json.loads(reply["body"])
        problems = [str(v) for v in validate_envelope(state)]
        if not problems:
            node = node_of(state, "vehicle.monitor")
            on = action_of(state, "vehicle.device", "monitor")["value"]
            off = node["state"] == "absent" and node["why"]["code"] == "switched_off"
            if off == on:
                problems.append(f"monitor switch={on} but node={node['state']}")
        return problems
    except (ValueError, KeyError, StopIteration, TypeError) as err:
        return [f"unreadable: {err!r}"]


# ---- capture ---------------------------------------------------------------------------------


class Capture:
    def __init__(self, host, console):
        self.host = host
        self.console = console
        self.client = Client(host)
        self.rows = {}

    def quiet(self, row, name, exchange):
        """Run one request and record the observable state around it."""
        before = observe(self.client.settled())
        reply = exchange()
        reply["before"], reply["after"] = before, observe(self.client.settled())
        self.rows.setdefault(row, {})[name] = reply
        return reply

    def samples(self):
        return [
            [int(x) for x in m.groups()[1:]]
            for line in list(self.console.lines)
            if (m := LINE.search(line))
        ]

    def next_samples(self, count=3):
        start = len(self.samples())
        return wait_for(
            "heap lines",
            lambda: s[start:] if len(s := self.samples()) >= start + count else None,
        )

    def reads(self):
        c = self.client
        first = c.get(STATE)
        self.rows["state-open"] = {"get": first}
        self.rows["page-open"] = {"get": c.get("/")}
        seq = c.state()["seq"]
        top = 4294967295
        queries = {
            "unknown_key": "x=1",
            "after_text": "after=abc",
            "after_negative": "after=-1",
            "after_overflow": "after=4294967296",
            "path_unknown": "path=nope",
            "path_unknown_after": f"path=nope&after={seq}",
            "after_current": f"after={seq}",
            "long_path_after_max": f"path={LONGEST}&after={top}",
            "after_max_long_path": f"after={top}&path={LONGEST}",
            "long_path_after_current": f"path={LONGEST}&after={seq}",
            "over_capacity": "after=1&x=".ljust(len(LONGEST) + 23, "a"),
        }
        self.rows["query-rules"] = {
            name: c.get(f"{STATE}?{q}") for name, q in queries.items()
        }
        c.set("device/logging", True)
        self.rows["query-rules"]["after_post"] = c.get(f"{STATE}?after={seq}")
        c.set("device/logging", False)

    def auth(self):
        q, c = self.quiet, self.client
        press = ACTIONS + "device/press"
        anon = Client(self.host)
        q("login", "no_credentials", lambda: anon.send("POST", press, b""))
        q(
            "login",
            "wrong_password",
            lambda: anon.send(
                "POST",
                press,
                b"",
                {"Authorization": digest(anon.mint(), press, 1, "nope")},
            ),
        )
        q("login", "accepted", lambda: c.post("device/press"))
        for name, action in (("node", "nope/x"), ("key", "device/nope")):
            q("not-found", f"{name}_with_login", lambda a=action: c.post(a))
            q(
                "not-found",
                f"{name}_without",
                lambda a=action: anon.send("POST", ACTIONS + a, b""),
            )

    def actions(self):
        q, c = self.quiet, self.client
        row = "round-trips"
        q(row, "switch_on", lambda: c.set("device/logging", True))
        q(row, "switch_off", lambda: c.set("device/logging", False))
        q(row, "select", lambda: c.set("device/mode", "run"))
        q(row, "number", lambda: c.set("device/interval", 12))
        q(row, "form_switch", lambda: c.post("device/logging", b"value=true", FORM))
        c.set("device/logging", False)

        row = "refusals"
        for name, action, body, ctype in (
            ("out_of_range", "interval", b'{"value":99}', "application/json"),
            ("unknown_option", "mode", b'{"value":"x"}', "application/json"),
            ("wrong_type", "logging", b'{"value":"x"}', "application/json"),
            ("junk", "logging", b"junk", "application/json"),
            ("curl_form_default", "logging", b'{"value":true}', FORM),
            (
                "too_large",
                "mode",
                b'{"value":"' + b"a" * 300 + b'"}',
                "application/json",
            ),
        ):
            reply = q(
                row,
                name,
                lambda a=action, b=body, t=ctype: c.post(f"device/{a}", b, t),
            )
            reply["recorded"] = action_of(c.state(), "vehicle.device", action)["result"]

        row = "transport"
        q(row, "no_length", lambda: c.post("device/press", length=False))
        q(
            row,
            "form_over_1k",
            lambda: c.post("device/press", b"v=" + b"a" * 1500, FORM),
        )

        row = "button-bodies"
        for name, body, ctype in (
            ("value_false", b'{"value":false}', "application/json"),
            ("other_key", b'{"x":1}', "application/json"),
            ("form_value", b"value=off", FORM),
            ("form_other", b"x=1", FORM),
            ("empty", b"", None),
            ("empty_object", b"{}", "application/json"),
        ):
            q(row, name, lambda b=body, t=ctype: c.post("device/press", b, t))

        row = "utf8-nul"
        q(row, "utf8_raw", lambda: c.set("device/mode", "läuft ✓"))
        q(row, "longest_option", lambda: c.set("device/mode", LONG_OPTION))
        q(row, "utf8_escaped", lambda: c.set("device/mode", "läuft ✓", True))
        q(row, "oversized", lambda: c.set("device/mode", "ä" * 40))
        q(
            row,
            "oversized_form",
            lambda: c.post(
                "device/mode", urlencode({"value": "ä" * 40}).encode(), FORM
            ),
        )
        q(row, "nul_value", lambda: c.set("device/mode", "run\0x"))
        q(row, "nul_form", lambda: c.post("device/mode", b"value=run%00", FORM))
        q(
            row,
            "nul_ignored_key",
            lambda: c.post(
                "device/mode",
                b'{"a\\u0000":1,"value":"run"}',
                "application/json",
            ),
        )

        row = "numbers"
        for name, text in (
            ("large", "1e38"),
            ("over_float", "1e39"),
            ("over_double", "1e400"),
            ("nan", "NaN"),
            ("infinity", "Infinity"),
        ):
            body = f'{{"value":{text}}}'.encode()
            q(
                row,
                name,
                lambda b=body: c.post("device/interval", b, "application/json"),
            )
        for name in ("nan", "inf"):
            q(
                row,
                f"form_{name}",
                lambda n=name: c.post("device/interval", f"value={n}".encode(), FORM),
            )
        state = c.state()
        self.rows[row]["sensors"] = {
            key: value_of(state, "vehicle.edge", key) for key in ("huge", "nan", "inf")
        }

    def origin(self):
        q, c = self.quiet, self.client
        foreign, same = {"Origin": FOREIGN}, {"Origin": f"http://{self.host}"}
        on = b'{"value":true}'
        json_type = "application/json"
        row = "origin"
        q(
            row,
            "foreign_json",
            lambda: c.post("device/logging", on, json_type, foreign),
        )
        q(
            row,
            "foreign_form",
            lambda: c.post("device/logging", b"value=true", FORM, foreign),
        )
        q(row, "foreign_button", lambda: c.post("device/press", headers=foreign))
        anon = Client(self.host)
        press = ACTIONS + "device/press"
        q(row, "foreign_anonymous", lambda: anon.send("POST", press, b"", foreign))
        q(row, "foreign_get", lambda: anon.get(STATE, foreign))
        q(row, "same_anonymous", lambda: anon.send("POST", press, b"", same))
        q(row, "same_login", lambda: c.post("device/press", headers=same))

    def replay(self):
        q = self.quiet
        row = "replay"
        press, logging = ACTIONS + "device/press", ACTIONS + "device/logging"
        json_header = {"Content-Type": "application/json"}

        def raw(uri, header, body=b"", extra=None):
            sent = {"Authorization": header, **(extra or {})}
            return Client(self.host).send("POST", uri, body, sent)

        c = Client(self.host)
        used = digest(c.mint("device/logging"), logging, 1)
        q(row, "first", lambda: raw(logging, used, b'{"value":false}', json_header))
        q(row, "same", lambda: raw(logging, used, b'{"value":false}', json_header))
        q(
            row,
            "other_value",
            lambda: raw(logging, used, b'{"value":true}', json_header),
        )
        q(row, "other_route", lambda: raw(press, used))
        unknown = re.sub(r'nonce="\w+"', f'nonce="{"0" * 32}"', c.challenge)
        q(row, "unknown_nonce", lambda: raw(press, digest(unknown, press, 1)))

        def flood():
            for _ in range(8):
                Client(self.host).mint()

        old = Client(self.host).mint()
        flood()
        q(row, "evicted", lambda: raw(press, digest(old, press, 1)))
        old = Client(self.host).mint()
        flood()
        q(row, "evicted_wrong_pw", lambda: raw(press, digest(old, press, 1, "nope")))
        live = Client(self.host).mint()
        q(row, "granted", lambda: raw(press, digest(live, press, 1)))
        flood()
        q(row, "survives_flood", lambda: raw(press, digest(live, press, 2)))

    def busy(self):
        self.rows["busy"] = {
            "pairs": [
                [self.client.post("device/press") for _ in range(2)] for _ in range(10)
            ]
        }

    def parallel(self):
        stop = threading.Event()
        polls, problems = [], []

        def poll():
            c = Client(self.host)
            while not stop.is_set():
                reply = c.get(STATE)
                polls.append(reply["status"])
                problems.extend(validity(reply))

        def hammer(_):
            c = Client(self.host)
            replies = []
            for _ in range(5):
                for _ in range(20):
                    reply = c.post("device/press")
                    if reply["status"] not in (0, 401):
                        break
                    c.close()
                    c.challenge = None if reply["status"] == 0 else c.challenge
                    time.sleep(random.uniform(0.02, 0.2))
                replies.append(
                    [
                        reply["status"],
                        reply["body"] if reply["status"] in (409, 503) else "",
                    ]
                )
            return replies

        def safe(index):
            try:
                return hammer(index)
            except Refused as err:  # no challenge under load is an outcome, not a crash
                return [[0, str(err)]]

        poller = threading.Thread(target=poll)
        poller.start()
        try:
            with ThreadPoolExecutor(20) as pool:
                replies = [r for batch in pool.map(safe, range(20)) for r in batch]
        finally:
            stop.set()
            poller.join()
        self.rows["parallel"] = {
            "replies": replies,
            "polls": len(polls),
            "problems": problems[:5],
            "after": validity(self.client.get(STATE)),
        }

    def bleed(self):
        pairs = []
        for i in range(100):
            if i % 2:
                sent, action = None, "press"
                reply = self.client.post("device/press")
            else:
                sent, action = 1 + i % 59, "interval"
                body = json.dumps({"value": sent, "pad": ""})
                body = json.dumps({"value": sent, "pad": "p" * (200 - len(body))})
                reply = self.client.post(
                    "device/interval", body.encode(), "application/json"
                )
            pairs.append({"action": action, "sent": sent, "reply": reply})
        self.rows["body-bleed"] = {"pairs": pairs}

    def limit_and_switch_off(self):
        c = self.client
        for row, action, values in (
            ("limit", "supply/setpoint", {"ok": 10, "crossed": 70, "back": 10}),
            ("switch-off", "device/monitor", {"ok": True, "off": False, "back": True}),
        ):
            node = "vehicle.supply" if row == "limit" else "vehicle.monitor"
            self.rows[row] = {}
            for name, value in values.items():
                reply = c.set(action, value)
                state = c.settled()
                self.rows[row][name] = {
                    "status": reply["status"],
                    "seq": state["seq"],
                    "node": node_of(state, node),
                    "problems": [str(v) for v in validate_envelope(state)],
                }

    def toggle(self):
        stop = threading.Event()
        polls = []

        def poll():
            c = Client(self.host)
            while not stop.is_set():
                reply = c.get(STATE)
                seq = on = None
                if reply["status"] == 200:
                    state = json.loads(reply["body"])
                    seq = state["seq"]
                    on = action_of(state, "vehicle.device", "monitor")["value"]
                polls.append(
                    {"seq": seq, "monitor": on, "problems": validity(reply)[:2]}
                )

        poller = threading.Thread(target=poll)
        poller.start()
        statuses = []
        try:
            for i in range(30):
                statuses.append(
                    self.client.set("device/monitor", bool(i % 2))["status"]
                )
                time.sleep(0.15)
        finally:
            stop.set()
            poller.join()
        self.rows["toggle-polling"] = {"polls": polls, "statuses": statuses}

    def heap_and_expiry(self):
        aged = Client(self.host)
        press = ACTIONS + "device/press"
        challenge = aged.mint()
        granted = aged.send(
            "POST", press, b"", {"Authorization": digest(challenge, press, 1)}
        )
        minted = time.monotonic()

        def states(count):
            bad = 0
            for _ in range(count):
                bad += self.client.get(STATE)["status"] != 200
            return bad

        states(50)
        time.sleep(10)
        before = self.next_samples()
        bad = states(600)
        time.sleep(10)
        after = self.next_samples()
        self.rows["heap"] = {"before": before, "after": after, "failed_requests": bad}

        print("waiting for the nonce to expire", flush=True)
        time.sleep(max(0, minted + NONCE_LIFETIME_S + 5 - time.monotonic()))
        self.quiet(
            "replay",
            "expired",
            lambda: Client(self.host).send(
                "POST", press, b"", {"Authorization": digest(challenge, press, 2)}
            ),
        )
        self.rows["replay"]["expired"]["granted"] = granted["status"]

    def restart(self):
        stop = threading.Event()
        statuses = []

        def load():
            c = Client(self.host)
            while not stop.is_set():
                try:
                    statuses.append(c.post("device/press")["status"])
                except Refused:
                    statuses.append(0)
                    time.sleep(0.2)

        before = self.samples()
        # The log so far is the run's uptime record; a restart is expected only after it.
        self.rows["no-reboot"] = {"samples": before}
        thread = threading.Thread(target=load)
        thread.start()
        try:
            time.sleep(1)
            pressed = Client(self.host).post("device/reboot")
            time.sleep(8)
        finally:
            stop.set()
            thread.join()
        time.sleep(20)
        self.client.close()
        self.client.challenge = None
        self.rows["restart-load"] = {
            "pressed": pressed["status"],
            "statuses": statuses,
            "old_up": before[-1][1],
            "samples": self.samples()[len(before) :],
            "after": validity(self.client.get(STATE)),
        }

    def run(self):
        for step in (
            self.reads,
            self.auth,
            self.actions,
            self.origin,
            self.replay,
            self.busy,
            self.parallel,
            self.bleed,
            self.limit_and_switch_off,
            self.toggle,
            self.heap_and_expiry,
            self.restart,
        ):
            print(f"== {step.__name__}", flush=True)
            step()
        lines = list(self.console.lines)
        self.rows["stack"] = {
            "marks": [[m[1], int(m[2])] for line in lines if (m := STACK.search(line))],
            "panics": [line for line in lines if PANIC.search(line)][:5],
        }
        return {"rows": self.rows}


# ---- grading ---------------------------------------------------------------------------------

# row -> name -> (status, result code, state unchanged). "unchanged": seq and entities.
EXPECT = {
    "login": {
        "no_credentials": (401, None, True),
        "wrong_password": (401, None, True),
        "accepted": (202, "queued", False),
    },
    "not-found": {
        "node_with_login": (404, None, True),
        "key_with_login": (404, None, True),
        "node_without": (401, None, True),
        "key_without": (401, None, True),
    },
    "round-trips": dict.fromkeys(
        ("switch_on", "switch_off", "select", "number", "form_switch"),
        (202, "queued", False),
    ),
    "refusals": {
        "out_of_range": (422, "out_of_range", False),
        "unknown_option": (422, "unknown_option", False),
        "wrong_type": (400, "wrong_type", False),
        "junk": (400, "invalid_body", False),
        "curl_form_default": (400, "invalid_body", False),
        "too_large": (400, "body_too_large", False),
    },
    "transport": {
        "no_length": (411, None, True),
        "form_over_1k": (400, None, True),
    },
    "button-bodies": {
        **dict.fromkeys(
            ("value_false", "other_key", "form_value", "form_other"),
            (400, "invalid_body", False),
        ),
        "empty": (202, "queued", False),
        "empty_object": (202, "queued", False),
    },
    "utf8-nul": {
        "utf8_raw": (202, "queued", False),
        "longest_option": (202, "queued", False),
        "utf8_escaped": (202, "queued", False),
        "oversized": (422, "unknown_option", False),
        "oversized_form": (422, "unknown_option", False),
        "nul_value": (400, "invalid_body", False),
        "nul_form": (400, "invalid_body", False),
        "nul_ignored_key": (400, "invalid_body", False),
    },
    "numbers": {
        "large": (422, "out_of_range", False),
        "over_float": (422, "out_of_range", False),
        "over_double": (422, "out_of_range", False),
        "nan": (400, "invalid_body", False),
        "infinity": (400, "invalid_body", False),
        "form_nan": (422, "out_of_range", False),
        "form_inf": (422, "out_of_range", False),
    },
    "origin": {
        "foreign_json": (403, None, True),
        "foreign_form": (403, None, True),
        "foreign_button": (403, None, True),
        "foreign_anonymous": (403, None, True),
        "foreign_get": (403, None, True),
        "same_anonymous": (401, None, True),
        "same_login": (202, "queued", False),
    },
    "replay": {
        "first": (202, "queued", False),
        "same": (401, None, True),
        "other_value": (401, None, True),
        "other_route": (401, None, True),
        "unknown_nonce": (401, None, True),
        "evicted": (401, None, True),
        "evicted_wrong_pw": (401, None, True),
        "granted": (202, "queued", False),
        "survives_flood": (202, "queued", False),
        "expired": (401, None, True),
    },
}
ENTITIES = ("presses", "logging", "mode", "interval")
# Accepted exchanges: the one entity field that must follow, and its new value.
EFFECT = {
    ("login", "accepted"): ("presses", None),
    ("round-trips", "switch_on"): ("logging", True),
    ("round-trips", "switch_off"): ("logging", False),
    ("round-trips", "select"): ("mode", "run"),
    ("round-trips", "number"): ("interval", 12),
    ("round-trips", "form_switch"): ("logging", True),
    ("button-bodies", "empty"): ("presses", None),
    ("button-bodies", "empty_object"): ("presses", None),
    ("utf8-nul", "utf8_raw"): ("mode", "läuft ✓"),
    ("utf8-nul", "longest_option"): ("mode", LONG_OPTION),
    ("utf8-nul", "utf8_escaped"): ("mode", "läuft ✓"),
    ("origin", "same_login"): ("presses", None),
    ("replay", "granted"): ("presses", None),
    ("replay", "survives_flood"): ("presses", None),
}
QUERIES = {
    "unknown_key": 400,
    "after_text": 400,
    "after_negative": 400,
    "after_overflow": 400,
    "path_unknown": 404,
    "path_unknown_after": 404,
    "after_current": 204,
    "long_path_after_max": 200,
    "after_max_long_path": 200,
    "long_path_after_current": 204,
    "over_capacity": 400,
    "after_post": 200,
}


def require(problems, condition, text):
    if not condition:
        problems.append(text)


def grade_exchange(row, name, reply):
    status, code, unchanged = EXPECT[row][name]
    problems = []
    require(problems, reply["status"] == status, f"status {reply['status']}!={status}")
    result = None
    if code is not None and reply["status"] == status:
        result = json.loads(reply["body"])["result"]
        require(
            problems,
            result["why"]["code"] == code,
            f"code {result['why']['code']}!={code}",
        )
    before, after = reply["before"], reply["after"]
    if unchanged:
        require(problems, before == after, f"changed {before} -> {after}")
    else:
        effect = EFFECT.get((row, name))
        for field in ENTITIES:
            want = before[field]
            if effect and effect[0] == field:
                want = before[field] + 1 if field == "presses" else effect[1]
            require(
                problems,
                after[field] == want,
                f"{field}={after[field]!r} want {want!r}",
            )
    challenge = reply["headers"].get("www-authenticate", "")
    if status == 401:
        require(problems, challenge.startswith("Digest "), "no Digest challenge")
    if row in ("refusals", "button-bodies", "utf8-nul", "numbers"):
        require(problems, status == 202 or result is not None, "no result")
    if row == "refusals":
        recorded = reply.get("recorded") or {}
        require(
            problems,
            recorded.get("state") == "refused"
            and (recorded.get("why") or {}).get("code") == code,
            f"tree records {recorded}",
        )
    if row == "utf8-nul" and name.startswith("oversized") and result:
        require(problems, result["value"] is None, "oversized text echoed")
    if row == "replay":
        stale = "stale=TRUE" in challenge
        if name in {"evicted_wrong_pw", "same"}:
            # A wrong password never gets stale; a spent count with good credentials does.
            require(problems, stale == (name == "same"), f"stale={stale}")
        if name in ("evicted", "expired"):
            require(problems, stale, "no stale=TRUE")
        if name == "expired":
            require(problems, reply.get("granted") == 202, "nonce never granted")
    return [f"{name}: {p}" for p in problems]


def grade_state_open(data):
    reply = data["get"]
    problems = [] if reply["status"] == 200 else [f"status {reply['status']}"]
    require(
        problems, reply["headers"].get("transfer-encoding") == "chunked", "not chunked"
    )
    if not problems:
        problems = [str(v) for v in validate_envelope(json.loads(reply["body"]))][:5]
    return problems, f"{len(reply['body'])} bytes, chunked"


def grade_page_open(data):
    reply = data["get"]
    head = reply["headers"]
    problems = [] if reply["status"] == 200 else [f"status {reply['status']}"]
    for key, want in (
        ("content-encoding", "gzip"),
        ("cache-control", "no-store"),
        ("x-content-type-options", "nosniff"),
        ("content-type", "text/html; charset=utf-8"),
    ):
        require(problems, head.get(key) == want, f"{key}={head.get(key)}")
    require(problems, "content-security-policy" in head, "no CSP")
    require(problems, reply["magic"] == "1f8b", "body is not gzip")
    return problems, "200 gzip no-store nosniff CSP, no login"


def grade_query_rules(data):
    problems = [
        f"{name}: {data[name]['status']}!={want}"
        for name, want in QUERIES.items()
        if data[name]["status"] != want
    ]
    return (
        problems,
        f"{len(QUERIES)} queries, longest path {len(LONGEST)} chars with after",
    )


def grade_busy(data):
    replies = [r for pair in data["pairs"] for r in pair]
    problems = [
        f"status {r['status']} {r['body'][:60]}"
        for r in replies
        if not (
            r["status"] == 202
            or (r["status"] == 409 and r["body"] == '{"error":"busy"}')
        )
    ]
    busy = sum(r["status"] == 409 for r in replies)
    return problems[:5], f"{len(replies)} back-to-back POSTs, {busy} busy"


def grade_parallel(data):
    count = {}
    for status, _ in data["replies"]:
        count[status] = count.get(status, 0) + 1
    problems = list(data["problems"]) + list(data["after"])
    for status, body in data["replies"]:
        if status not in (0, 401, 202, 409, 503):
            problems.append(f"status {status}")
        if status == 503 and body:
            problems.append(f"503 with body {body[:40]}")
        if status == 409 and body != '{"error":"busy"}':
            problems.append(f"409 body {body[:40]}")
    require(problems, count.get(202, 0) > 0, "no 202")
    require(problems, data["polls"] > 0, "no state poll")
    return problems[:5], (
        f"20 workers: {count} (0 = connection refused/reset, 401 = challenge evicted), "
        f"{data['polls']} state polls"
    )


def grade_body_bleed(data):
    problems = []
    for i, pair in enumerate(data["pairs"]):
        reply = pair["reply"]
        if reply["status"] != 202:
            problems.append(f"{i} {pair['action']}: status {reply['status']}")
            continue
        body = json.loads(reply["body"])
        if body["key"] != pair["action"] or body["result"]["value"] != pair["sent"]:
            problems.append(
                f"{i}: sent {pair['action']} {pair['sent']}, got {body['key']} "
                f"{body['result']['value']}"
            )
    return problems[:5], f"{len(data['pairs'])} alternating POSTs matched"


def grade_limit(data):
    problems = []
    ok, crossed, back = data["ok"], data["crossed"], data["back"]
    for name, step in data.items():
        require(problems, step["status"] == 202, f"{name}: {step['status']}")
        problems.extend(step["problems"][:3])
    require(problems, ok["node"]["state"] == "ok", f"start {ok['node']['state']}")
    why = crossed["node"]["why"] or {}
    require(problems, crossed["node"]["state"] == "degraded", "not degraded")
    require(problems, why.get("code") == "limit", f"why {why.get('code')}")
    evidence = why.get("evidence", {})
    want = {"value": "level", "level": "warn", "reading": 70, "bound": {"above": 50}}
    require(problems, evidence == want, f"evidence {evidence}")
    require(problems, back["node"]["state"] == "ok", "did not return to ok")
    require(problems, ok["seq"] < crossed["seq"] < back["seq"], "seq did not advance")
    return (
        problems,
        f"seq {ok['seq']}<{crossed['seq']}<{back['seq']}, evidence {evidence}",
    )


def grade_switch_off(data):
    problems = []
    ok, off, back = data["ok"], data["off"], data["back"]
    for name, step in data.items():
        require(problems, step["status"] == 202, f"{name}: {step['status']}")
        problems.extend(step["problems"][:3])
    why = off["node"]["why"] or {}
    require(problems, ok["node"]["state"] == "ok", f"start {ok['node']['state']}")
    require(problems, off["node"]["state"] == "absent", "not absent")
    require(problems, why.get("code") == "switched_off", f"why {why.get('code')}")
    require(
        problems,
        why.get("evidence") == {"action": "vehicle.device/monitor"},
        f"evidence {why.get('evidence')}",
    )
    require(problems, back["node"]["state"] == "ok", "did not return to ok")
    require(problems, ok["seq"] < off["seq"] < back["seq"], "seq did not advance")
    return problems, f"absent/switched_off, seq {ok['seq']}<{off['seq']}<{back['seq']}"


def grade_toggle_polling(data):
    polls = data["polls"]
    problems = [p for poll in polls for p in poll["problems"]][:5]
    require(problems, all(s == 202 for s in data["statuses"]), "a toggle was not 202")
    seqs = [p["seq"] for p in polls if p["seq"] is not None]
    require(problems, seqs == sorted(seqs), "seq went backwards")
    seen = {p["monitor"] for p in polls}
    require(problems, {True, False} <= seen, f"polls saw only {seen}")
    return problems, f"{len(data['statuses'])} toggles, {len(polls)} consistent polls"


def grade_heap(data):
    def median(samples, index):
        return statistics.median(s[index] for s in samples)

    free = [median(data[k], 2) for k in ("before", "after")]
    largest = [median(data[k], 3) for k in ("before", "after")]
    problems = []
    require(problems, data["failed_requests"] == 0, f"{data['failed_requests']} failed")
    require(problems, largest[0] - largest[1] <= 1024, "largest block shrank > 1 KB")
    return problems, f"600 state requests: free {free}, largest {largest}"


def grade_no_reboot(data):
    ups = [s[1] for s in data["samples"]]
    problems = [] if ups and ups == sorted(ups) else ["uptime went backwards"]
    return (
        problems,
        f"{len(ups)} console samples, uptime to {ups[-1] if ups else 0} ms",
    )


def grade_restart_load(data):
    problems = list(data["after"])
    samples = data["samples"]
    require(problems, data["pressed"] == 202, f"reboot action {data['pressed']}")
    fresh = [s for s in samples if s[1] < data["old_up"]]
    require(problems, bool(fresh), "no new boot seen")
    ups = [s[1] for s in fresh]
    require(problems, ups == sorted(ups), "rebooted more than once")
    require(problems, len(fresh) >= 3, "new boot not observed for long enough")
    resets = sorted({s[0] for s in fresh})
    require(problems, resets == [RST_SW], f"reset reason {resets}")
    odd = set(data["statuses"]) - {0, 202, 401, 409, 503}
    require(problems, not odd, f"statuses {odd}")
    return problems, f"{len(data['statuses'])} POSTs around one software restart"


def grade_stack(data):
    marks = data["marks"]
    problems = list(data["panics"])
    kinds = {kind for kind, _ in marks}
    require(problems, {"state", "action"} <= kinds, f"log lines seen: {sorted(kinds)}")
    low = min((free for _, free in marks), default=0)
    require(problems, low >= 1024, f"high-water {low} < 1024")
    return (
        problems,
        f"httpd stack high-water min {low} B free over {len(marks)} responses",
    )


GRADERS = {
    "state-open": grade_state_open,
    "page-open": grade_page_open,
    "query-rules": grade_query_rules,
    "busy": grade_busy,
    "parallel": grade_parallel,
    "body-bleed": grade_body_bleed,
    "limit": grade_limit,
    "switch-off": grade_switch_off,
    "toggle-polling": grade_toggle_polling,
    "heap": grade_heap,
    "no-reboot": grade_no_reboot,
    "restart-load": grade_restart_load,
    "stack": grade_stack,
}


def grade_numbers(data):
    sensors = data["sensors"]
    problems = []
    huge = sensors["huge"]["value"]
    require(problems, huge is not None and abs(huge / 3e38 - 1) < 1e-3, f"huge={huge}")
    for key in ("nan", "inf"):
        value = sensors[key]
        require(
            problems,
            value["value"] is None and value["classification"] == "sna",
            f"{key}={value['value']} {value['classification']}",
        )
    return problems


def grade(capture):
    """{row: {"ok": bool, "evidence": str}}. A row without its evidence fails."""
    rows = capture["rows"]
    results = {}
    for row in (*GRADERS, *EXPECT):
        try:
            data = rows[row]
            if row in EXPECT:
                problems = [
                    p
                    for name in EXPECT[row]
                    for p in grade_exchange(row, name, data[name])
                ]
                if row == "numbers":
                    problems += grade_numbers(data)
                evidence = f"{len(EXPECT[row])} requests as specified"
            else:
                problems, evidence = GRADERS[row](data)
        except (KeyError, ValueError, TypeError, StopIteration, IndexError) as err:
            problems, evidence = [f"missing evidence: {err!r}"], ""
        results[row] = {
            "ok": not problems,
            "evidence": "; ".join(map(str, problems[:6])) if problems else evidence,
        }
    return results


def report(results):
    for row, result in results.items():
        print(f"{row}\t{'PASS' if result['ok'] else 'FAIL'}\t{result['evidence']}")
    return 0 if all(r["ok"] for r in results.values()) else 1


# ---- main ------------------------------------------------------------------------------------


@bench_lock.cli_guard
def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--out", type=Path, help="new evidence directory")
    mode.add_argument("--grade", type=Path, help="re-grade a capture.json")
    parser.add_argument(
        "--host",
        type=lambda v: str(IPv4Address(v)),
        help="override console IPv4 address",
    )
    args = parser.parse_args(argv)
    if args.grade:
        return report(grade(json.loads(args.grade.read_text(encoding="utf-8"))))
    records = bench_lock.require_held("cyan", "yellow", "purple")
    if records[bench_lock.board_id("yellow")].get("image") != IMAGE:
        parser.error(f"yellow: held session must have flashed {IMAGE}")
    args.out.mkdir(parents=True, exist_ok=True)
    if any(args.out.iterdir()):
        parser.error("--out must be empty")
    try:
        with Console(args.out / "console.log") as console:

            def address():
                for line in reversed(list(console.lines)):
                    if (m := LINE.search(line)) and m[1] != "0.0.0.0":
                        return m[1]
                return None

            host = args.host or wait_for("an IPv4 address on the console", address, 90)
            wait_for(
                "the portal",
                lambda: Client(host).get(STATE)["status"] == 200 or None,
            )
            run = Capture(host, console)
            try:
                capture = run.run()
            finally:
                # Keep what was captured, also when a step could not finish.
                (args.out / "capture.json").write_text(
                    json.dumps({"rows": run.rows}, indent=1), encoding="utf-8"
                )
    except (Refused, OSError, ValueError, KeyError, StopIteration) as err:
        print(f"REFUSED - {err!r}", file=sys.stderr)
        return 2
    (args.out / "capture.json").write_text(
        json.dumps(capture, indent=1), encoding="utf-8"
    )
    results = grade(capture)
    (args.out / "results.json").write_text(
        json.dumps(results, indent=1), encoding="utf-8"
    )
    return report(results)


if __name__ == "__main__":
    sys.exit(main())
