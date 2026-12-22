# `portal` — specification

One self-describing state tree per device, served as one web page plus a JSON API from ESPHome's
shared `web_server_base`, with optional controls (actions) behind a login that guards only those
controls.

This document is the contract for `components/portal/`. Behaviour that is not here is not required;
behaviour that contradicts it is a bug in one of the two (§11). Requirements carry an ID
(`PTL-…`, `PS-…`) and are stated once, in the section they belong to; §12 maps them to tests.
Sources are named as file + symbol, relative to `components/portal/` unless another root is given.
"v2" is the wire format `schema_version: 2`; "v1.5" marks its additive extensions (`level`,
`links`, action extension keys, `not_requested`, `switched_off`).

---

## 1. Goals and non-goals

- **G1** One generic external component that serves a declared tree of nodes (values, series,
  children, actions) at `GET /api/v1/state` and a single embedded page at `GET /`.
- **G2** The state stays readable for every v2 consumer: existing keys and rules hold; new
  information appears only as new keys, which a consumer that does not know them ignores.
- **G3** Vehicle-neutral: nothing in the component, the page or the tests names a vehicle, board or
  bench. Position (`owns`) is declared in YAML, never derived from which components are compiled.
- **G4** One httpd per device: the portal is a handler on `web_server_base`, shared with
  `captive_portal` (§8).
- **G5** Actions exist only when declared in YAML, and every invocation resolves into the tree
  (running / accepted / refused, with reason and age).
- **G6** The device can never be locked out by its own configuration: viewing never needs a login;
  `auth:` is required for actions and guards only those writes.

Non-goals: peer mounting (`peers` stays `[]`), runtime roles, live CAN frame views, a built-in data
provider for series, an absence provider beyond `switch_off`, Arduino and non-ESP32 targets.

---

## 2. Runtime model

| context | does | never does |
|---|---|---|
| httpd task of `web_server_base` (serialized: one request at a time) | routing, origin and login checks, request parsing and evaluation, fingerprint and `seq`, rendering, series providers | call an entity method, read live entity state |
| ESPHome main loop | sampling, absence predicates, every entity call; entity callbacks stamp publish times | HTTP |

Sampling is request-driven. There is no periodic sampling: a pass of the main loop costs the portal
nothing unless a request or an action is waiting, because the loop can run thousands of passes per
second under bus load.

1. A state request, or an authenticated POST to a known action, advances the requested generation,
   wakes the loop with `enable_loop_soon_any_context()` and waits up to 100 ms for exactly that
   generation. A late signal of an earlier, timed-out generation does not satisfy it.
2. `Portal::loop()` fills one sample: values, absence verdicts, the AP link, action state and
   limits, results and pending slots. It publishes the generation, signals, and only then runs the
   actions that were pending in that sample. If the action mutex is taken, it retries on the next
   pass.
3. The httpd task evaluates and renders from that frozen sample; there is no second copy. The loop
   writes the sample again only for a newer generation, which the serialized httpd task requests
   only after it finished streaming.
4. The loop disables itself when no generation is owed and no action is pending. A pass with
   action work alone does not sample.

`mutex_` protects only the live action results and the pending slots. The httpd task owns the
nonces, the body buffer and the 4096-byte chunk buffer. Series elements are the one exception to the
frozen sample: providers are called on the httpd task while rendering (§4.6).

Codegen emits the node, series, value, action and limit definitions as constant tables in flash.
RAM holds one entity pointer per value and action, one reading per value, one text slot per text
value and one sample plus runtime state per action.

---

## 3. Component layout

```
components/portal/
  __init__.py      config schema, final validation, codegen, provider registry
  portal.h/.cpp    ESPHome binding: AsyncWebHandler, sampling, action dispatch, HTTP
  portal_core.h    freestanding core: <cstddef>, <cstdint>, <cstring> only, no ESPHome/IDF, no
                   allocation. State derivation, envelope emitter, fingerprint, request parsing,
                   action evaluation, route matcher. Namespace esphome::portal::core
  index.html       the built-in page (gzipped into flash at codegen)
```

What the host can test belongs in `portal_core.h`; `portal.cpp` only binds entities and HTTP.

---

## 4. YAML surface

```yaml
portal:
  id: portal                   # optional
  port: 80                     # optional, default 80; sets web_server_base's port
  build: "demo-1"              # required, string -> served_by.build
  board: demo                  # optional identity (all three, or the identity is "unknown")
  node_id: 0x0A                # optional; int or int-string, normalised to "0xA"
  mac: "02:00:00:00:00:01"     # optional; 6 hex octets, normalised upper-case
  owns: [vehicle]              # optional list of node ids (4.2)
  root_label: Vehicle          # optional, default "Vehicle"; label of the synthetic root
  text_max: 48                 # optional 16..256, default 48; bytes per text value incl. NUL
  submodule_size: 12           # optional int >= 1; required iff a node declares submodule_position
  web_asset: my_page.html      # optional path (relative to the YAML); replaces index.html
  lang: en                     # optional en (default) | de; page render texts only (4.9)
  layout:                      # optional; UI hints for the page (4.9)
    tabs: [ <tab>, ... ]
  auth:                        # required with actions; guards only POST actions
    username: !secret web_username
    password: !secret web_password
  tree: [ <node>, ... ]        # required, >= 1 node; the children of the synthetic root
```

### 4.1 Node

| key | type | rule |
|---|---|---|
| `segment` | `[a-z][a-z0-9_]*` | required; unique among siblings |
| `kind` | non-empty string | required; open vocabulary |
| `label` | non-empty string | required |
| `budget_ms` | int 1..4294967295, or null (`null`/`~`/empty/`none`) | optional; omitted -> derived (4.4) |
| `values` | list of value (4.3), >= 1 | optional |
| `series` | series (4.5) | optional |
| `children` | list of node, >= 1 | optional |
| `actions` | list of action (4.7), >= 1 | optional |
| `role` / `roles_available` | identifier (at most 39 bytes) / list of them | `role` requires a non-empty `roles_available` containing it |
| `absent` | why-code | the node is `absent` with this code |
| `absent_when` | `{provider, source, <provider args>}` | provider from the registry (4.6); requires `absent` unless the provider has a default why-code |
| `unknown_when` | `{value, equals, why}` | `value` is one of this node's own values bound to a `text_sensor`; not combinable with `children` |
| `trust_from` | value key | same target rule as `unknown_when.value`; the text `CONFIRMED` gives `trust: "confirmed"` |
| `submodule_position` | int >= 1 | unique across the whole tree |
| `on_demand` | bool, default false | the values are only published when asked for (5.3 `not_requested`); requires `values` |
| `borrow` | list of `{action, before?}`, >= 1 | UI hint only (4.9) |

A top-level node's id is its `segment`; a child's id is `<parent id>.<segment>`. The synthetic root
has id and kind `car` (kept for wire compatibility) and label `root_label`; the root's children
carry bare ids. The top-level segment `car` is reserved, a nested one is allowed.

Cross-field rules, each a config error naming the offender:

- `absent` without `absent_when` excludes `values`, `children`, `role`, `unknown_when`, `series`
  and `actions`. With `absent_when` only `role` and `unknown_when` are excluded: the node keeps its
  values and still emits them while absent, so a page can show them as "off" with the reason.
- The evidence-gated why-codes `never_announced`, `no_transfer`, `crc_fail`, `negative_response`
  are refused in `unknown_when.why`, and in `absent` unless the chosen provider declares evidence
  for exactly that code.
- Value keys are unique per node, a series key must not equal one of them, and action keys are
  unique per node.
- A node with a `binary_sensor` value may not declare a positive `budget_ms`: ESPHome does not
  report an unchanged boolean, so its age is the time since the last change and a budget would turn
  a healthy boolean stale.

### 4.2 `owns`

- Each entry is the id of a node in `tree` and is listed once; anything else is an error.
- With `board`, `node_id` and `mac` all set, `owns` must be non-empty: an identity with
  `served_by.state: ok` must own something.
- `served_by.components` is the sorted list of top-level config keys minus `substitutions`,
  `packages`, `esphome`, `external_components`. It is informational; `owns` never follows from it.

### 4.3 Value

| key | rule |
|---|---|
| `key` | `[a-z][a-z0-9_]*`, required |
| `label` | non-empty, required |
| `unit` | string, optional (absent -> JSON null) |
| `decimals` | 0..6, default 0 |
| `cadence_ms` | int 1..4294967295, optional; forbidden on `binary_sensor` |
| exactly one of `sensor` / `text_sensor` / `binary_sensor` | entity id |
| `expert` | bool, default false; UI hint (4.9): the page hides the value unless "expert" is on or the value is not fine |
| `warn`, `bad` | `{below: float, above: float}`, at least one key; `sensor` values only |
| `warn_when`, `bad_when` | bool; `binary_sensor` values only |

Limits drive the value's `level` (5.3). `below: x` matches a reading `< x`, `above: x` one `> x`,
`bad_when: b` / `warn_when: b` one `== b`; `bad` is checked before `warn`. A limit on the wrong kind
of value is a config error. Bounds must be finite and fit float32 (maximum magnitude
3.4028234663852886e38; a nonzero bound must not round to zero). Limits live in flash and cost no heap
and nothing per request.

A text longer than `text_max - 1` bytes is not emitted; the value becomes `degraded` (5.3).

### 4.4 Budget derivation

An explicit `budget_ms` (int or null) wins. Otherwise: no own values, or any own value without
`cadence_ms` -> null; else `3 * max(cadence_ms)`, an error above 4294967295 ms. The result is written
back into the validated config (visible in `esphome config`). A component-level `budget_ms` is a
config error with an explanatory message.

### 4.5 Series

| key | rule |
|---|---|
| `key`, `label` | as for values |
| `unit` | optional |
| `index_base` | int 0..2147483647, required |
| `index_frame` | `[a-z][a-z0-9_]*` or explicit null, **required** |
| `count` | 1..64, required |
| `decimals` | 0..6, default 0 |
| `provider`, `source`, provider args | optional, all-or-nothing, from the registry (4.6) |

Without a provider every element is a hole. The wire key `pack_index_base` is derived and written
back as `resolved_pack_index_base`, from the nearest node at or above the series that declares
`submodule_position`:

| nearest position | `index_frame` | `pack_index_base` |
|---|---|---|
| none | any | null |
| found | `submodule_cell` | `(position - 1) * submodule_size + index_base`; above 2147483647 -> config error |
| found | null | config error (an unnamed frame never gets an offset) |
| found | any other | null |

A duplicate `submodule_position`, or one without the top-level `submodule_size`, is a config error.

### 4.6 Provider registry

Another external component adds providers by calling these at import time:

```python
register_absent_provider(name, *, args: dict[str, validator], source_type: MockObjClass,
                         body: str, evidence: str | None = None, for_why: tuple[str, ...] = (),
                         default_why: str | None = None)
register_series_provider(name, *, args: dict[str, validator], source_type: MockObjClass,
                         body: str)
```

An unknown provider is an error listing the registered names; missing or extra args are errors.
`source` is `cv.use_id(source_type)`. Codegen emits one thunk per distinct (provider, args), named
deterministically (`portal_prov_<provider>_<argletter><value>...`).

**`body` contract (public: other components write these).** `body` is the C++ body of a function
returning `bool`. It is expanded with Python `str.format(**args)` over the **validated** arg values;
literal braces are written `{{` / `}}`; an unknown placeholder is a `KeyError` at codegen, which the
registering component's tests must catch. In scope:

| provider kind | thunk signature | in scope |
|---|---|---|
| absent | `bool f(void *ctx)` | `source`: `<source_type> *`, **may be `nullptr`**; return `true` = absent (a null `source` must yield `true`) |
| series | `bool f(void *ctx, uint16_t index, esphome::portal::core::SeriesElement *out)` | `source`: `<source_type> *`, never `nullptr` (the thunk returns `false` first); `index`: zero-based ordinal; `out`: element to fill (`cls` in `r s i -`, `has_value`, `value`); return `false` = hole |

An absent body runs on the main loop during sampling. **A series body runs on the httpd task** while
the response is rendered, so it must be safe to read `source` from there. Each element is asked for
once per response. The thunk follows `#include "esphome.h"`, so the headers of every compiled
component are visible.

**Built-in absent provider `switch_off`** (no extra args, `source`: a `switch` id):

```yaml
- segment: monitor
  values: [ ... ]                       # kept, see 4.1
  absent_when: {provider: switch_off, source: monitor_switch}
  # absent: switched_off                # optional, this is the default
```

The node is `absent` while the switch is off or missing. `why.evidence` is
`{"action": "<node id>/<key>"}`, the first action in the tree (pre-order, YAML order) whose `switch:`
is that same entity, so a page can put the switch next to the cause; without one it is `{}`.

### 4.7 Action

```yaml
actions:
  - key: logging            # [a-z][a-z0-9_]*, unique per node
    label: Logging          # non-empty
    switch: logging_switch  # exactly one of switch / button / select / number
  - key: interval
    label: Interval
    number: interval_number
    decimals: 1             # number only, 0..6, default 2
    group: Settings         # optional UI hint (4.9): non-empty section name
  - key: send
    label: Send
    button: send_button
    confirm: hold           # optional UI hint (4.9): only `hold` exists
    before:                 # optional UI hint (4.9): set these first, in order
      - {action: ecus/target, value: "a"}
```

What an action may do is §6.2 (PTL-ACT); its config rules are PTL-ACT-1, PTL-ACT-14, PTL-V-5 and
PTL-V-8. The portal never changes an entity's own state logic (`restore_mode`, optimistic, etc.), and
a domain's control code compiles only when that domain is in the build.

### 4.8 Component-level validation

**PTL-V-1** The component shall validate only on ESP32 with ESP-IDF.
*Accept:* ESP8266 and ESP32-Arduino configs are rejected. *Source:* `__init__.py` `CONFIG_SCHEMA`.

**PTL-V-2** The component shall depend on `network`, auto-load `web_server_base`, and reject a config
that also has `web_server:`, naming both: both serve `/` on the one server, and `web_server`'s login
would govern the portal's. The portal replaces `web_server`.
*Accept:* `portal` + `web_server` is rejected; `web_server` is never loaded.
*Source:* `__init__.py` `DEPENDENCIES`, `AUTO_LOAD`, `_final_validate`.

**PTL-V-3** `port` shall default to 80, reach `web_server_base::set_port`, and reject 32767 and 65535
(they wedge `httpd_stop()`). *Source:* `__init__.py` `_port`, `to_code`.

**PTL-V-4** `web_asset:` shall resolve relative to the YAML, and a missing file shall be an error
naming the path. *Source:* `__init__.py` `_web_asset`.

**PTL-V-5** `auth:` shall be required whenever a node declares actions, require a non-empty `username`
and `password`, allow no other key (`protect:` does not exist), and emit `USE_WEBSERVER_AUTH` and
`USE_WEBSERVER_AUTH_DIGEST` only when present.
*Accept:* actions without `auth:` are rejected with the instruction to add credentials or remove the
actions; a read-only config needs no `auth:`.
*Source:* `__init__.py` `AUTH_SCHEMA`, `_check_tree`, `to_code`.

**PTL-V-6** The component shall consume 3 sockets (`socket.consume_sockets(3, "portal")`); the
listening socket is `web_server_base`'s. *Source:* `__init__.py` `_consume_sockets`.

**PTL-V-7** Codegen shall emit `USE_PORTAL` and these sizes; only text values occupy text slots.
*Source:* `__init__.py` `to_code`.

| define | value |
|---|---|
| `PORTAL_MAX_NODES` | tree nodes + 1 (root) |
| `PORTAL_MAX_VALUES`, `PORTAL_MAX_ACTIONS` | declared count, at least 1 |
| `PORTAL_TEXT_VALUES` | values bound to a text sensor, may be 0 |
| `PORTAL_TEXT_MAX` | `text_max`; the text pool is `PORTAL_TEXT_VALUES * PORTAL_TEXT_MAX` bytes |
| `PORTAL_PATH_MAX` | longest dotted id + 1 |

**PTL-V-8** An action shall have a unique key per node (`[a-z][a-z0-9_]*`), a non-empty label, and
`decimals` (0..6, default 2) only on a number; each option of a select that is known at config time
shall be under 64 UTF-8 bytes and contain no NUL.
*Source:* `__init__.py` `ACTION_SCHEMA`, `_validate_action`, `_select_option`, `_final_validate`.

### 4.9 UI hints (static, injected into the page at codegen)

The page-only keys (`lang`, `layout`, value `expert` and limits, action `confirm` / `group` /
`before`, node `borrow`) become one JSON object. Before the page is gzipped, codegen replaces every
occurrence of the token `/*PORTAL_UI*/null` in it (built-in or `web_asset:`) by that JSON; a page
reads it as `const UI = /*PORTAL_UI*/null;` (null = no hints). A page without the token is embedded
byte for byte. The hints cost flash only; the device never reads them back.

```json
{"lang": "de",
 "tabs": [{"label": "Drive", "glance": ["bat.main/soc"], "nodes": []},
          {"label": "Bus", "glance": ["can0/awake"], "nodes": ["can0", "ecus"]}],
 "values": {"can0/rec": {"expert": true, "warn": {"above": 95}, "bad": {"above": 127}},
            "can0/bus_off": {"bad_when": true}},
 "actions": {"dev/restart": {"confirm": "hold", "group": "Device"},
             "ecus/send": {"before": [{"action": "ecus/target", "value": "A"}]}},
 "borrow": {"ecus.a": [{"action": "ecus/service"},
                       {"action": "ecus/send", "before": [{"action": "ecus/target", "value": "a"}]}]}}
```

- All five top-level keys are always present. `tabs` is `[]` without `layout` (the page then makes
  one tab per root node).
- `values`, `actions` and `borrow` carry an entry only where a hint is set, and inside it only the
  keys that are set (`expert` only when true). Whole numbers are written as integers.
- A value or action ref is `<node id>/<key>`. An unknown ref is a config error listing the valid ones.
- The JSON is compact UTF-8 with every `<` written `\u003c`, so no string can close the `<script>`
  element it lands in.
- `layout.tabs`: 0..5 tabs of `label` (non-empty, required), `glance` (0..4 value refs, default `[]`)
  and `nodes` (dotted node ids, default `[]`).
- `borrow` renders another node's action on this node's page and, when it is used there, first sets
  the `before` entries (same rules as PTL-ACT-14). The POST still goes to the referenced action's
  path. Use it instead of declaring the same control again per child node: each declared action costs
  RAM.

---

## 5. Wire format (`schema_version: 2`)

Producer: `portal_core.h`. Validator: `script/portal_schema.py`, `validate_envelope(obj) ->
list[Violation]`.

### 5.1 Envelope

**PTL-WIRE-1** The envelope shall carry `schema_version` 2, `seq`, `series_legend`, `served_by`,
`peers` `[]`, `links`, then `path` and `ancestor_role` only with `?path=`, then `tree`, in that order.
`ancestor_role` is the nearest strict ancestor that declares a role, `{node,label,role}`, or `null`.
*Accept:* the core's output is byte-identical to the golden fixtures.
*Source:* `portal_core.h` `write_envelope`.

**PTL-WIRE-2** `seq` shall start at 1 and advance by one (wrapping to 1, never 0) whenever the
fingerprint changes. The httpd task computes the fingerprint for each state request and each evaluated
POST, so a change that reverses between two requests leaves `seq` unchanged. The
first recorded POST advances `seq` even if no state was requested before it.

| in the fingerprint | not in it |
|---|---|
| every value's reading and derived state, `absent_when` verdicts, `links`, every action's value, `enabled`, `result.state` and `result.why.code` | ages, series elements, number limits, `result.value` |

*Accept:* age alone leaves `seq`; a reading, a stale crossing, an action value, `enabled` or result
change and an AP change each advance it.
*Source:* `portal.cpp` `Portal::update_seq_`; `portal_core.h` `fingerprint`.

A client that must follow what the fingerprint omits fetches without `after` from time to time (§7).

**PTL-WIRE-3** `series_legend` shall be
`{"r":"real","s":"SNA","i":"implausible","-":"not measured"}` iff the emitted (possibly narrowed)
tree carries at least one emitted series, else `null`. *Source:* `portal_core.h` `write_envelope`.

`links` is a list of `{rel, label, href}`, all non-empty, `href` starting with `/`; its content is
PTL-AP-3.

### 5.2 `served_by`

**PTL-WIRE-4** `served_by` shall be
`{board, node_id, mac, state, why, uptime_ms, build, owns, components}`. With `board`, `node_id` and
`mac` all set: `state: "ok"`, `why: null`, `owns` from YAML. Otherwise the three are null, `state` is
`"unknown"`, `why.code` is `"no_identity"` and `owns` is `[]`, whatever YAML says.
*Source:* `portal_core.h` `write_served_by`.

### 5.3 Node

**PTL-WIRE-5** Every node shall carry exactly `id`, `kind`, `label`, `state`, `why`, `provenance`,
`values`, `series`, `children`, `actions`, in this order, then `role` and `roles_available` only when a
role is declared, and derive its state by the table below. *Source:* `portal_core.h` `resolve`,
`classify_value`, `describe_node_reason`.

`why` is null iff `state` is `ok`, otherwise `{code, detail, since_ms, evidence}`. The first matching
row gives `why.code`:

| # | condition | `state` | `why.code` | evidence |
|---|---|---|---|---|
| 1 | `absent`, or the `absent_when` verdict | `absent` | the declared code | the provider's, else `{}` |
| 2 | `unknown_when` matches | `unknown` | `unknown_when.why` | `{}` |
| 3 | `on_demand` and no own value has a reading | `unknown` | `not_requested` | `{}` |
| 4 | an own value without a usable reading: never published, non-finite, empty text, text over the cap | `degraded` | `entities_unavailable` | `{}` |
| 5 | an own value at `level` `warn` or `bad` | `degraded` | `limit` | below |
| 6 | an own non-boolean value older than a known budget | `stale` | `stale_data` | `{}` |
| 7 | a child that is not `ok` | `degraded` | `child_degraded` | `children: {id: state}` |

- A non-ok child also lifts a stale parent (row 6) to `state: degraded`; its `why.code` stays
  `stale_data`. It never changes an `absent` or `unknown` parent. A `not_requested` child is quiet: it
  neither lifts its parent nor appears in the evidence.
- `limit` evidence is `{"value": "<key>", "level": "warn"|"bad", "reading": <reading>, "bound":
  {...}}`. The worst value wins, a tie goes to the first in YAML order. `reading` is the value as
  emitted; `bound` is the limit that matched: `{"below": x}`, `{"above": x}` (the fewest decimals that
  represent x, at most 6) or `{"when": b}`.
- This producer emits only the five states above. `refused`, `silent`, `down`, `unreachable` and
  `incompatible` are v2 vocabulary of other producers.
- `provenance` is `null` on a strict ancestor of an owned node, otherwise
  `{origin:"local", board, node_id, age_ms, budget_ms, trust, seq}`. `age_ms` is the oldest known age
  among the own values (for `unknown_when` the age of its target), null for an absent or
  `not_requested` node; `trust` is `"confirmed"` or
  `"assumed"` (4.1 `trust_from`).

**PTL-WIRE-6** Each value shall carry `key, label, unit, value, raw, raw_hex, classification, state,
why`, then `level`.

- `value` is null iff `classification` is `sna`. A finite number keeps its magnitude even when the
  scaled integer exceeds uint64; there is no saturation. A non-finite number is `sna`, never cast to
  an integer. An empty text is `sna` (`value_not_available`) too: a text_sensor has no NaN, so `""` is
  how a source such as uds reports no data. A boolean has `raw: null`.
- `level` is `"ok"`, `"warn"`, `"bad"`, or `null` without limits or without a reading. It never changes
  the value's own `state`/`why`; it feeds row 5 above.
- An age counts from the last publish, taken with `millis()` on both ends, not the loop start time. For
  a binary_sensor it counts from the last change: its first state and the first one after an
  invalidation count, republishing an unchanged state does not.

*Accept:* large finite numbers keep magnitude; an empty text is absent, not ok; a publish after the
loop pass started has age 0, not a wrapped age.
*Source:* `portal_core.h` `write_value`, `classify_value`; `portal.cpp` `Portal::setup`,
`Portal::sample_`.

A series carries `key, label, unit, index_base, index` (null)`, index_frame, values, class,
pack_index_base`. `class` and `values` pair up: `r` real and `i` implausible carry a number, `s` (SNA,
also a non-finite reading) and `-` (hole) carry null. An absent node carries `series: null`.

### 5.4 Action entry

**PTL-WIRE-7** Each action shall carry the seven v2 keys, then the eight extension keys, in this order.
*Source:* `portal_core.h` `write_action`.

```json
{"key": "logging", "label": "Logging", "method": "POST",
 "path": "/api/v1/actions/vehicle.logger/logging",
 "enabled": true, "why": null, "body": {"value": "bool"},
 "control": "switch", "value": true, "options": null,
 "min": null, "max": null, "step": null, "unit": null,
 "result": {"state": "accepted", "why": {"code": "applied", "detail": null,
            "since_ms": null, "evidence": {}}, "age_ms": 2140, "value": true}}
```

| key | meaning |
|---|---|
| `path` | `/api/v1/actions/<node id>/<key>`; `method` is always `"POST"` |
| `enabled`, `why` | PTL-ACT-11; `why` is null iff `enabled` |
| `body` | the request shape: `{"value":"bool"}` (switch), `{"value":"string"}` (select), `{"value":"number"}` (number), `null` (button) |
| `control` | `switch` / `button` / `select` / `number` |
| `value` | current entity state: bool, string or number with `decimals`; `null` for a button and for an entity without state |
| `options` | select: the option strings as of setup; else `null` |
| `min`, `max`, `step` | number: from the entity's traits, with `decimals`; ESPHome's number setup always sets them, and the validator rejects `null` here. Else `null` |
| `unit` | number: unit of measurement or `null`; else `null` |
| `result` | `null` until first invoked since boot; then the last result (5.5) |

### 5.5 Action result

**PTL-WIRE-8** A result shall be `{state, why, age_ms, value}`. `why` is always an object; its `code` is
`queued` for `running`, `applied` for `accepted`, and for `refused` one of `invalid_body`,
`wrong_type`, `out_of_range`, `unknown_option`, `disabled`, `body_too_large`. `age_ms` is the time since
the result was set. `value` is the requested value as parsed, `null` for a button or an unparseable
body. *Source:* `portal_core.h` `write_action_result`.

`accepted` means only that the main loop dispatched the action (PTL-ACT-2). The entity calls return
nothing, so a call the entity itself rejects (for example in `NumberCall::perform()`) is still
`accepted`, and so is an action whose entity pointer is null, where no call is made. Whether it took
effect shows in the action's `value` and in bound values.

### 5.6 Validator contract (`script/portal_schema.py`)

The validator is the conformance gate for v2 envelopes from this producer and from older v2 producers.
It is not the page: the page ignores unknown keys, the validator does not.

**PTL-SCH-1** `validate_envelope` shall never raise and shall return a list of violations; the CLI
`script/portal_schema.py FILE...` shall exit 0 iff every file is readable JSON and valid, 1 otherwise,
and `-q` shall suppress `OK`. *Source:* `validate_envelope`, `main`.

**PTL-SCH-2** The key sets of envelope, `served_by`, peer, node, value, series, action, result, why,
provenance, `ancestor_role` and `links` entries shall be closed: an extra key is `unknown_key`, a
missing required key is `missing_key` (in a link `link_missing_key`). Optional are only: envelope
`links`, `path`, `ancestor_role`; node `role`, `roles_available`; value `level`; action `control`,
`value`, `options`, `min`, `max`, `step`, `unit`, `result`.
*Source:* `_check_key_order` (checks membership, not order) and its callers.

**PTL-SCH-3** Older v2 envelopes shall pass: no `links`, seven-key actions, `series.class: null`,
non-empty `peers`, no `level`, and every v2 state under its rules. *Source:* `_validate_peer`,
`_validate_action`, `_validate_series`, `_validate_node`.

**PTL-SCH-4** The validator shall not check key order: another producer may serialise differently. This
producer's order is pinned by the golden fixtures (PS-M1-08).

**PTL-SCH-5** Every rule of §5 shall have its violation code, including: `series_legend` is exactly the
object of PTL-WIRE-3 or `null`, and `null` iff the tree carries no series; the `links` shape; the type
of each extension key; `unknown_control`; `min`/`max`/`step` non-null for a number and null for any
other control. *Source:* `_validate_series_legend`, `_validate_links`, `_validate_action_extension`,
`_validate_node`.

**PTL-SCH-6** The v1.5 rules shall apply only when their key or code is present.
*Source:* `_validate_value`, `_check_v15_why`.

| violation | when |
|---|---|
| `unknown_level` | `level` outside `ok`/`warn`/`bad`/`null` |
| `level_without_reading` | non-null `level` on a value with `value: null` |
| `node_ok_with_limit` | a node `ok` with a value at `warn`/`bad` |
| `limit_evidence_mismatch` | `limit` evidence without `value` (string), `level` (`warn`/`bad`), `reading` or `bound` (object), or naming a value whose `level` differs |
| `not_requested_inconsistent` | `not_requested` on a state other than `unknown`, or on a node with a value that has a reading |
| `switched_off_inconsistent` | `switched_off` on a state other than `absent` |

---

## 6. HTTP surface

**PTL-HTTP-1** The portal shall claim GET `/`, GET `/api/v1/state` (query ignored for matching), the
POST action route per PTL-ACT-1, and, only while the AP is active, every other GET per PTL-AP-2; no
other method or path. Anything unclaimed falls through to the other handlers on `web_server_base` or its
404. *Source:* `portal_core.h` `match_route`; `portal.cpp` `Portal::canHandle`.

| route | method | login | responses |
|---|---|---|---|
| `/` | GET | never | 200 (PTL-HTTP-2) |
| `/api/v1/state` | GET | never | 200, 204, 400, 404, 503 (§6.1) |
| `/api/v1/actions/<node>/<key>` | POST | required | §6.2 |
| any other path while the AP is active | GET | never | 302 (§6.3) |

Every one of them answers 403 first if the origin policy rejects the request (PTL-ACT-5).

**PTL-HTTP-2** `GET /` shall answer 200 with the gzipped asset, `text/html; charset=utf-8`,
`Content-Encoding: gzip`, `Cache-Control: no-store`, `X-Content-Type-Options: nosniff` and the CSP
`default-src 'self'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; connect-src 'self'`.
*Source:* `portal.cpp` `Portal::serve_frontend_`.

### 6.1 State transport rules

The rows apply in this order; every error has an empty body. *Source for all:* `portal.cpp`
`Portal::serve_state_`, `Portal::request_snapshot_`.

| ID | rule | response |
|---|---|---|
| **PTL-HTTP-5** | the loop shall supply the requested generation within 100 ms, else | 503 |
| **PTL-HTTP-3** | the query shall fit the generated capacity (longest configured id plus `path=`, `&after=4294967295` and NUL), be extractable with a `path` no longer than the longest id, carry `path` or `after` when non-empty, and have a decimal uint32 `after`, else | 400 |
| **PTL-HTTP-4** | a `path` shall name a node, checked before `after`, else | 404 |
| **PTL-HTTP-4** | `after` equal to the sample's `seq` shall answer | 204 |

*Accept:* `?x=1`, `?after=abc`, `?after=-1`, `?after=4294967296` and a query of exactly the capacity ->
400; the longest configured `path` with `after=4294967295`, in either order -> 200;
`?path=nope&after=<seq>` -> 404.

**PTL-HTTP-6** The state body shall stream as chunked JSON (`Cache-Control: no-store`) in frames of at
most 4096 bytes from the sample of that request's generation, so the response buffer never grows with
the tree. A failed chunk send ends the response.
*Accept:* a tree over 4096 bytes spans frames and validates; a flush failure propagates; a source entity
that changes while the response is rendered does not change values, verdicts or links in it.
*Source:* `portal.cpp` `Portal::flush_chunk`; `portal_core.h` `ChunkWriter`.

### 6.2 Actions

The portal registers no ESPHome automation action, condition or trigger, and transmits nothing itself.
It reaches a bus only by driving an entity bound in YAML, through that entity's own code and
automations and with exactly the gates of the [TX gate matrix](ARCHITECTURE.md#tx-gate-matrix) rows
those reach ([§Indirect TX paths](ARCHITECTURE.md#indirect-tx-paths)). Bound to the gateway switch, a
POST re-enables or disables every new CAN TX admission (rows (c)–(l)).

| control | entity call on the main loop | accepted value |
|---|---|---|
| switch | `turn_on()` / `turn_off()` | bool |
| button | `press()` | none |
| select | `make_call().set_option(text).perform()` | one of the options as of setup |
| number | `make_call().set_value(x).perform()` | finite, inside the sampled `min`/`max` |

**Request body.** `Content-Type: application/x-www-form-urlencoded` carries `value=<text>`; any other
content type is read as JSON `{"value": <bool|string|number>}`.

**Order of checks.** The rows apply top to bottom:

| situation | HTTP | recorded in tree | response body |
|---|---|---|---|
| origin rejected | 403 | no | server error response |
| login missing or invalid, also for an unknown node or key | 401 | no | empty |
| unknown node or key | 404 | no | empty |
| `Content-Type` header unreadable or over 4095 bytes | 400 | no | empty |
| no sample within 100 ms, or action mutex not obtained within 200 ms | 503 | no | empty |
| action disabled | 409 | `refused` / `disabled` | result JSON |
| previous invocation still pending | 409 | no (the running result stays) | `{"error":"busy"}` |
| body over 256 bytes, even if it does not parse | 400 | `refused` / `body_too_large` | result JSON |
| not parseable, no `value` on a non-button, content on a button, decoded NUL | 400 | `refused` / `invalid_body` | result JSON |
| wrong type | 400 | `refused` / `wrong_type` | result JSON |
| number non-finite or outside `[min, max]` | 422 | `refused` / `out_of_range` | result JSON |
| select value not an option | 422 | `refused` / `unknown_option` | result JSON |
| valid | 202 | `running` / `queued`, later `accepted` / `applied` | result JSON |

`web_server_idf` rejects two requests before the portal sees them, so they are never recorded: a POST
without `Content-Length` -> 411 (for a button send an empty body, `curl -X POST -d ''`), and a form body
over `CONFIG_HTTPD_MAX_REQ_HDR_LEN` (1024 bytes) -> 400. `curl -d` without a JSON content type sends a
form body, so `{"value":...}` sent that way is `invalid_body`.

**Execution.** An action's `running` can be seen by requests whose sample captured the pending slot; the
next sample shows `accepted`. Three interleavings are intended:

- A pass that finds the mutex taken leaves the remaining commands for a later pass (PTL-ACT-4).
- If the entity becomes unavailable while a command is pending, a further POST records
  `refused`/`disabled` over `running`; the queued command still runs and then records `accepted`.
- If a pending command completes between the sample and the record of a refusal, the completion stays
  in the live result and the response still carries the refusal.

**PTL-ACT-1** The portal shall drive an entity only through an action declared in YAML on a node and
bound to exactly one `switch`, `button`, `select` or `number` of the matching domain, and shall claim the
POST route only when the build declares at least one action. *Accept:* zero or two entity keys, an id of
the wrong domain and a missing id are config errors; without actions `match_route` returns `ROUTE_NONE`
for every POST.
*Source:* `__init__.py` `_validate_action`, `to_code`; `portal_core.h` `match_route`.
*Rationale:* nothing is controllable by default (G5).

**PTL-ACT-2** `perform_action_` shall be the only code that calls an entity, and it shall make exactly
the one call of the table above for the action's control with the parsed value.
*Source:* `portal.cpp` `Portal::perform_action_`.

**PTL-ACT-3** No entity method shall run on the httpd task: `serve_action_` shall only validate, record
and fill the action's one pending slot under `mutex_`; `run_actions_` shall take each pending value, call
`perform_action_` outside the mutex and then record `accepted`/`applied`.
*Accept:* after a 202 the entity is unchanged until the next `loop()`.
*Source:* `portal.cpp` `Portal::serve_action_`, `Portal::run_actions_`.
*Rationale:* entity code, and any automation that transmits, runs where every other ESPHome action runs;
the TX gates it reaches are loop-only.

**PTL-ACT-4** Each accepted POST shall cause exactly one entity call. While an action's slot is pending
and the action stays enabled, a further POST to it shall answer `409 {"error":"busy"}` without touching
the slot or the recorded result. `run_actions_` shall take commands with a zero-wait mutex try, and shall
clear the slot after the call with an unbounded wait, so that the call is never repeated.
*Source:* `portal.cpp` `Portal::run_actions_`, `Portal::serve_action_`.

**PTL-ACT-5** Every request the portal claims, GET or POST, shall pass `web_server_base`'s origin policy
(its allowlist, `allow any`, or same-host) before dispatch, whatever `auth:` says. A rejected origin gets
`403` and a WARN `no action dispatched`, and its body chunks never reach the portal's buffer. A request
without `Origin` passes. *Source:* `portal.cpp` `PortalOriginGuard`; esphome
`GuardMiddlewareHandler::check_origin_`.

**PTL-ACT-6** The action route shall check the login before anything else in `serve_action_`, and shall
fail closed with `401` when no `auth:` is configured or compiled. GET routes never check credentials.

- *Pass:* a Digest response that `web_server_idf` verifies, with `qop=auth`, a `uri` equal to `req->uri`
  including the query, a nonce issued by this portal and still live, and an 8-hex-digit `nc` greater than
  the last one that succeeded for that nonce. Only a success advances `nc`. Duplicate security fields and
  malformed, unreadable or oversized (over 4095 bytes) headers are refused.
- *Nonces:* eight fixed slots, each living five minutes from issue on a 64-bit clock. A new challenge
  takes an empty or expired slot, else the oldest never-used one, else the oldest in use. So
  unauthenticated requests evict a nonce that has granted an action only when all eight slots hold one.
- *Refusal:* `401`, empty body, no record, no `seq` change, no slot, and a fresh
  `WWW-Authenticate: Digest realm="Login Required", qop="auth", nonce, opaque`. `, stale=TRUE` is appended
  iff the digest itself verifies but the nonce or count was refused
  ([RFC 7616 §3.3](https://www.rfc-editor.org/rfc/rfc7616#section-3.3)), so a browser retries silently
  instead of prompting, also after a reboot. If the random source fails, the answer is `503`.
- *Log:* a refusal of a request with an `Authorization` header logs its reason at DEBUG; the header-less
  first leg of the handshake logs nothing.

*Source:* `portal.cpp` `parse_digest_fields`, `Portal::authorized_`, `Portal::find_live_nonce_`,
`Portal::nonce_slot_for_challenge_`, `Portal::send_unauthorized_`; esphome `check_digest_auth`.
*Limits:* Digest over plain HTTP is not a guard against someone on the same network. `qop="auth"` neither
authenticates the body nor encrypts: an observer can race an unused header with a changed value on the
same route, or attack captured credentials offline. Use a protected network. A reverse proxy that
rewrites the path or query breaks the URI binding and is unsupported.

**PTL-ACT-7** A POST whose `<node>/<key>` names no declared action shall get `404` with an empty body and
no record, once its credentials pass; a path with a `/` inside the node part or an empty part shall not be
claimed. *Accept:* `/api/v1/actions/nope/x` -> 404; `/api/v1/actions/dev/key/extra`, `//key` and `dev/` are
not claimed. *Source:* `portal.cpp` `Portal::serve_action_`; `portal_core.h` `match_route`.

**PTL-ACT-8** If a fresh sample is unavailable within 100 ms or the mutex is not obtained within 200 ms, a
POST shall get `503` with an empty body and nothing recorded. Every `503` the portal answers to a POST
records nothing, so the built-in page sends that POST again, at most three times, 100 ms apart; no other
status is retried. *Source:* `portal.cpp` `Portal::request_snapshot_`, `Portal::serve_action_`;
`index.html` `fetchRetry`.

**PTL-ACT-9** Request evaluation shall follow the order of checks above and change no sample. A body of 256
bytes is accepted. A button accepts only an empty body (whitespace allowed as JSON), an empty JSON object
or a zero-length form body; any JSON key or form field is `invalid_body`. Form switch values are
`true/false/on/off` (case-insensitive) and `1/0`; a form number is a decimal.
*Source:* `portal_core.h` `evaluate_action_json`, `evaluate_action_text`.

**PTL-ACT-10** A decoded NUL in a JSON key or string (ignored fields included) or in a form value shall be
`invalid_body`. A `\u` surrogate pair shall decode to its 4-byte UTF-8 character; a lone or mismatched half
is `invalid_body`. JSON literals are exact (`TRUE` is `invalid_body`), in ignored fields too. A text of 64
bytes or more shall be refused with result `value: null`. So no suffix or stand-in can alias a key or an
option, and no response echoes a split UTF-8 character.
*Source:* `portal_core.h` `parse_json_body`, `evaluate_action_text`, `value_from`.

**PTL-ACT-11** Switch and button actions shall always be enabled. A select or number shall be disabled
(`enabled: false`, `entity_unavailable`) while its entity has no state. A select with an option of 64 bytes
or more at setup shall be disabled for the whole run, advertise no options, log a WARN and set the status
warning; a select state that does not fit shall disable the action, with a warning, until it fits again.
The options are those of setup: a table the entity owns at runtime is copied, since the entity can replace
it while a request is served.
*Source:* `portal.cpp` `Portal::setup`, `Portal::sample_action_`; `portal_core.h` `action_enabled`.

**PTL-ACT-12** Every evaluated POST except busy shall be recorded in the action's result (state, code,
parsed value, time) under the mutex, advance `seq` per the fingerprint, and be answered with
`{"seq": <seq after recording>, "node", "key", "result"}` (`age_ms` 0, `application/json`,
`Cache-Control: no-store`). `run_actions_` shall record `accepted`/`applied` after the entity call whether or
not the entity acted on it. *Accept:* while the fingerprint is unchanged, the next state response has the
same `seq` and reports the result's age since it was recorded.
*Source:* `portal.cpp` `Portal::serve_action_`, `Portal::store_action_result_`; `portal_core.h`
`write_action_response`.

**PTL-ACT-13** `confirm`, `group` and `before` shall reach only the page's hints JSON; the firmware's action
table shall receive key, label, entity, control and `decimals` only, so a client that ignores the hints gets
the plain action. *Source:* `__init__.py` `build_ui_hints`, `to_code`.

**PTL-ACT-14** A `before[]` entry shall be `{action: <node id>/<key>, value}` naming a select, number or
switch action other than the action itself, with a value of that control's type that, where the target
entity's config is known, is one of the select's `options` or inside `[min_value, max_value]`; anything else
is a config error naming the reference. *Source:* `__init__.py` `_check_before`,
`_check_before_against_entities`.

**PTL-ACT-15** The built-in page shall send a `before[]` sequence one POST at a time in order and start the
next only after the state shows the previous result `accepted`. It shall abort the sequence, without the main
POST and with a visible error, on a refusal, a missing result, an HTTP, network or JSON failure, or when 4 s
pass after a prerequisite's POST was answered without completion, or its POST is not answered (PTL-ACT-17). A response arriving after the abort shall
not resume it. *Source:* `index.html` `presets`, `waitDone`, `doAction`.

**PTL-ACT-16** `web_server_base` serves until the restart, so shutdown and teardown shall destroy nothing the
httpd task uses (mutex, semaphore, buffers). The streamed POST body shall belong to the request that streamed
it: restarted at index 0 or for a new request, cleared after every handled request, and read only when the
request address matches and both the streamed total and the stored byte count equal the `Content-Length`.
*Accept:* a body from request N is never evaluated for N+1; an oversized body is still `body_too_large`.
*Source:* `portal.cpp` `Portal::handleBody`, `Portal::handleRequest`, `Portal::serve_action_`.

**PTL-ACT-17** The built-in page shall give up an action POST, `before[]` or main, that is not answered
within 30 s, its `503` repeats included: abort the request, send it no more, and show `unknown` with "No answer
in time", since the action may still have run. The action stays shown as running until then, and a later answer
shall change nothing. 30 s leaves time to type the password at the browser's prompt.
*Source:* `index.html` `send`, `doAction`, `fbHtml`.

### 6.3 AP fallback and captive detection

**PTL-AP-1** The AP shall count as active only when `captive_portal` is compiled (`USE_CAPTIVE_PORTAL`) and
`global_captive_portal->is_active()`. *Source:* `portal.cpp` `Portal::ap_active_`.

**PTL-AP-2** While the AP is active, every GET other than `/`, `/api/v1/state`, `/wifi`, `/config.json` and
`/wifisave` shall be answered `302` with `Location: http://<soft-AP IP>/` and `Cache-Control: no-store`, so a
phone's captive detection opens the portal. The three captive-portal paths are never claimed; POST is never
redirected. *Accept:* `/generate_204`, `/hotspot-detect.html`, `/connecttest.txt` and an arbitrary path -> 302;
the action route still works. *Source:* `portal_core.h` `match_route`; `portal.cpp` `Portal::serve_redirect_`.

**PTL-AP-3** `links` shall be `[{"rel":"wifi_setup","label":"WiFi setup","href":"/wifi"}]` while the AP is
active at the sample, else `[]`; a change shall advance `seq`.
*Source:* `portal.cpp` `Portal::sample_`; `portal_core.h` `write_envelope`.

---

## 7. Page (`index.html`)

- One file, no external resource, no build step; at most 64 KiB gzipped as embedded (`gzip -9`, mtime 0). No
  board name, address, MAC, vehicle name or private marker in it.
- `KINDS` names at least `vehicle`, `component`, `bus`, `device`, `ecu`, `charger`, `battery`, `logger`,
  `gateway`, `network`, `sensor`, `actuator`, `module`. An unknown kind renders generically and is named.
- Actions render per `control`: toggle, button, dropdown, number input with a set button (min/max/step), plus
  a result chip. A disabled action stays visible with its reason; an unknown `control` is shown disabled as
  unrecognised. Requests are `fetch` with JSON bodies; a 401 on a POST lets the browser's own Digest prompt
  handle the login.
- Repaint: the main view is held only during a hold-to-confirm press or a drag, and while a number input or a
  dropdown the user touched within the last 10 s has the focus. A focused toggle or button never holds it, or
  its result chip would not appear. Title, tabs, crumbs, status and links repaint regardless; navigation always
  repaints.
- Polling: once per second with `after`, and without `after` once the last full envelope is 5 s old, because
  provenance ages and series are not in the fingerprint.
- Clocks: between envelopes the page advances `served_by.uptime_ms` and `result.age_ms` by the time since the
  envelope arrived. It does not advance provenance ages: a value re-published unchanged gets younger without a
  new `seq`.
- Each entry of `links` is shown as a link in the header.

---

## 8. Integration with `web_server_base`

The portal is an `AsyncWebHandler` on `web_server_base`, not an own httpd. What a change must preserve:

- It registers `PortalOriginGuard` with `add_handler_without_auth()` and checks credentials itself on the POST
  route. The base's normal wrapper would put every GET behind the shared login (G6) and share the portal's
  credentials with other handlers.
- It writes through the raw `httpd_req_t` with `httpd_resp_send_chunk`. `AsyncResponseStream` buffers the whole
  response, and the raw path also omits the base's default `Access-Control-Allow-Origin: *`.
- It registers in `setup()` at priority `WIFI - 1`; `captive_portal` registers only when the AP starts and then
  accepts any GET. So the portal is asked first and must leave `captive_portal` its three paths (PTL-AP-2).
- `web_server_idf` fixes the httpd stack (4512 bytes in ESPHome 2026.11). No buffer of 256 bytes or more goes on
  the stack in the request path: the chunk, query, body and series buffers are members. The portal logs the
  stack high-water mark at VERBOSE after each state and action response (PS-M2-07).

---

## 9. Acceptance criteria

`PTL-<label>` is a second name of `PS-<label>` (`PTL-M3-04` = `PS-M3-04`). Test paths are shortened as in
§12. Status:

- **covered**: the named tests or compile fixtures.
- **bench 2026-10-12, repeat**: passed on the board run recorded in `tests/portal/BENCH.md`; login, sampling and ESPHome
  version changed since, so the row is owed again
  ([#143](https://github.com/kipp-ing/ESPCars/issues/143)).
- **GAP (bench)**: never shown on a board.

### Global

| ID | criterion | evidence | status |
|---|---|---|---|
| PS-G-01 | `script/check.sh` exits 0 | CI | covered |
| PS-G-02 | Nothing private (vehicle names, real MACs/IPs, captures, sibling-repo paths) in any tracked file, commit message or PR text. (First PR only: no existing component's files change.) | `test_asset.py::test_our_own_files_carry_nothing_private`, `::test_page_has_no_private_marker`; `test_envelope_parity.py::test_fixtures_are_fictional`; `script/check_no_private_data.py` | covered; commit and PR text by review |
| PS-G-03 | Every `tests/components/portal/test*.yaml` is in the CI compile matrix | `tests/test_build_components/test_composer.py::test_ci_coverage_and_unique_builds`; `tests/clang_tidy/test_runner.py::test_q5_matrix_covers_every_compile_fixture` | covered |
| PS-M0-01 | This file exists, is neutral and passes `check_no_private_data.py` | `test_asset.py::test_spec_exists_and_is_neutral` | covered |

### M1 — generic component

| ID | criterion | evidence | status |
|---|---|---|---|
| PS-M1-01 | The five files of §3 exist; `portal_core.h` includes only `<cstddef>`, `<cstdint>`, `<cstring>`, does not allocate and compiles in the host build | `test_asset.py::test_component_layout_exists`, `::test_portal_core_includes_only_the_freestanding_headers`, `::test_portal_core_allocates_nothing`; the host build | covered |
| PS-M1-02 | Every schema rule of §4.1, §4.3–§4.5 has an accepting and a rejecting case | `test_schema.py`, `test_review_b2.py` | covered |
| PS-M1-03 | The rules of §4.2; a config that compiles `isotp` but declares no `owns` and no identity is valid; `resolved_owns` equals YAML | `test_config_full.py::test_owns_entry_naming_no_node_is_rejected`, `::test_owns_duplicate_is_rejected`, `::test_complete_identity_without_owns_is_rejected`, `::test_complete_identity_with_empty_owns_is_rejected`, `::test_compiled_isotp_does_not_force_owns`, `::test_compiled_isotp_does_not_satisfy_identity`, `::test_resolved_owns_equal_yaml` | covered |
| PS-M1-04 | The registry of §4.6: exactly `switch_off` ships; an unknown provider is rejected with the registered names; a provider registered by the test validates; one deduplicated thunk per (provider, args) with the args, literal braces and names of the `body` contract | `test_registry.py`; `test_daumen.py::test_switch_off_defaults_absent_to_switched_off_and_keeps_values`, `::test_switch_off_rejects_extra_args_and_needs_a_source` | covered |
| PS-M1-05 | Root node: id and kind `car`, label `root_label` (default `Vehicle`) | `test_codegen.py::test_root_label_reaches_the_firmware`; `test_schema.py::test_root_label_override`, `::test_root_label_must_not_be_empty`; `test_portal_core.cpp: is_skeleton_node_marks_the_car_root_skeleton_above_an_owned_subtree`, `has_node_true_for_the_root_itself` | covered |
| PS-M1-06 | The `submodule_position` / `submodule_size` rules of §4.5 with the derived `resolved_pack_index_base` | `test_config_full.py::test_pack_index_base_*`, `::test_null_frame_*`, `::test_duplicate_submodule_position_is_rejected`, `::test_distinct_submodule_positions_are_accepted`, `::test_submodule_position_without_submodule_size_is_rejected`, `::test_submodule_size_without_any_position_is_accepted`; `test_schema.py::test_submodule_position_must_be_positive`, `::test_submodule_size_must_be_positive` | covered |
| PS-M1-07 | The core cases pass under ASan/UBSan: chunk framing at 4096, JSON escaping, number formatting, `parse_after`, `has_node`, derivation, child propagation, skeleton provenance, `path`/`ancestor_role` order and cycle guard, series pairing, clamp and legend, one absence evaluation per sample, fingerprint, flush failure | `test_portal_core.cpp` | covered |
| PS-M1-08 | Fictional golden fixtures validate with `portal_schema`, and at least one is byte-identical to the core's output | `test_envelope_parity.py::test_core_output_is_byte_identical_to_the_golden_fixture`, `::test_every_emitted_scenario_validates`, `::test_cli_validates_all_fixtures`; `test_wire_schema.py::test_golden_fixtures_validate` | covered |
| PS-M1-09 | PTL-SCH-1 … PTL-SCH-5: a rejecting case per rule, an accepting case per older form | `test_wire_schema.py` | covered |
| PS-M1-10 | `web_asset:` replaces the embedded bytes (gzip of the given file); PTL-V-4 | `test_codegen.py::test_web_asset_replaces_the_embedded_bytes`, `::test_default_asset_is_the_gzip_of_index_html`; `test_config_full.py::test_missing_web_asset_is_rejected_naming_the_path` | covered |
| PS-M1-11 | The first two rules of §7 (size, no external resource, no private marker, `KINDS`) | `test_asset.py::test_page_fits_64_kib_gzipped`, `::test_page_has_no_external_resource`, `::test_page_has_no_private_marker`, `::test_page_kinds_contain_the_neutral_nouns`, `::test_page_names_unknown_kinds_generically` | covered |
| PS-M1-12 | A config without actions and `auth:` validates and compiles | `test-minimal.esp32-c6-idf.yaml` | covered (compile) |

### M2 — on `web_server_base`

| ID | criterion | evidence | status |
|---|---|---|---|
| PS-M2-01 | No `httpd_start` in `components/portal/`; registration per §8 | `test_asset.py::test_no_own_httpd_in_the_component`, `::test_component_registers_via_web_server_base` | covered |
| PS-M2-02 | PTL-V-2 | as there | covered |
| PS-M2-03 | PTL-V-3; with `captive_portal` + `wifi: ap:` the config compiles | as there; `test_config_full.py::test_portal_without_web_server_loads_with_captive_portal_and_ap`; `test.esp32-c6-idf.yaml` | covered |
| PS-M2-04 | PTL-V-5 | as there; `test_codegen.py::test_actions_without_auth_fail_with_migration_error`; `test_config_full.py::test_actions_without_auth_are_rejected` | covered |
| PS-M2-05 | PTL-HTTP-1 and the claims of PTL-AP-2 | as there | covered |
| PS-M2-06 | The full test tree (> 4096 bytes) arrives chunked and complete on a board and passes `portal_schema.py` | bench | bench 2026-10-12, repeat |
| PS-M2-07 | httpd stack high-water mark after the full state is >= 1024 bytes | bench | bench 2026-10-12, repeat |
| PS-M2-08 | The table of §6.1 on a board (503 not required) | host as PTL-HTTP-3/4; bench | bench 2026-10-12, repeat |
| PS-M2-09 | With `auth:`: GET 200 without credentials, POST 401 with a Digest challenge and `seq` unchanged, `curl --digest` 202. A no-action image has no POST route | bench | bench 2026-10-12, repeat |
| PS-M2-10 | AP up, STA down: `http://192.168.4.1/` is the portal, the state validates and carries `wifi_setup`, `/wifi` and `/config.json` are the captive portal's | bench | bench 2026-10-12, repeat |
| PS-M2-11 | Static RAM, idle free heap and largest idle block of the test image recorded, against the previous component on its own httpd | `tests/portal/BENCH.md` has free heap and largest block | open: no comparison; that component no longer exists |
| PS-M2-12 | PTL-AP-2 on a board with `curl`; with the AP down those paths are not claimed and `links` is `[]`; a phone joining the AP opens the portal (optional) | host as PTL-AP-2; bench | bench 2026-10-12, repeat |
| PS-M2-13 | PTL-AP-3; the `links` shape has rejecting cases | as there | covered |

### M3 — actions

| ID | criterion | evidence | status |
|---|---|---|---|
| PS-M3-01 | PTL-ACT-1 and PTL-V-8: every control accepted, every key rule rejected | as there; `test_schema.py::test_all_four_controls_on_one_node` | covered |
| PS-M3-02 | A node without actions emits `"actions":[]`; a build without actions claims no POST route | `test_portal_actions.cpp: actions_ps_m3_02_node_without_actions_emits_empty_array`, `actions_ps_m3_02_post_route_is_not_claimed_without_actions`; `test_codegen.py::test_actions_storage_follows_declared_actions` | covered |
| PS-M3-03 | PTL-WIRE-7 and PTL-ACT-11 for each control, enabled and disabled; the entries validate | as there; `test_wire_schema.py::test_each_control_entry_is_valid`, `::test_disabled_select_without_state_is_valid` | covered |
| PS-M3-04 | PTL-ACT-9 and PTL-ACT-4 (busy not recorded) | as there | covered |
| PS-M3-05 | PTL-WIRE-2 for actions; `?after=<old seq>` returns a body after a POST | `test_portal_actions.cpp: actions_ps_m3_05_fingerprint_follows_value_enabled_result_but_not_age`, `actions_ps_m3_05_number_and_select_state_change_the_fingerprint` | **GAP (bench)**: `?after=` after a POST |
| PS-M3-06 | On a board: switch POST `true` -> 202 `running`, a following state shows `accepted`/`applied` and `value: true`, `false` reverts; the same for a select or number | bench | bench 2026-10-12, repeat |
| PS-M3-07 | On a board: unknown node or key 404 with credentials; POST without credentials 401 and `seq` unchanged; out of range 422, recorded | host as PTL-ACT-6/7/8; bench | bench 2026-10-12, repeat |
| PS-M3-08 | The page renders each control, the result chip and `links`, sends JSON via `fetch` and never asks for credentials on a GET | `test_asset.py::test_page_renders_each_control`, `::test_page_sends_json_via_fetch_post`, `::test_page_script_parses_with_node`, `::test_page_shows_envelope_links_and_never_asks_for_get_credentials` | covered |
| PS-M3-09 | PTL-ACT-3 | as there | covered |
| PS-M3-10 | Repaint hold and clocks of §7 | `test_page_core.py`; bench: a toggle shows its chip without moving the focus, clocks keep counting | bench 2026-10-12, repeat |

### M4 and M5 — fixtures and board

| ID | criterion | evidence | status |
|---|---|---|---|
| PS-M4-01 | A fictional vehicle with all value kinds, a series, all four controls on template entities (nothing on a vehicle bus), `auth:`, AP and `captive_portal` validates and compiles | `test.esp32-c6-idf.yaml`; `test_asset.py::test_build_yamls_transmit_on_no_bus` | covered (compile) |
| PS-M4-02 | The same with `web_asset:` | `test-asset.esp32-c6-idf.yaml` | covered (compile) |
| PS-M4-03 | `docs/portal-user-guide.md`, the README entry and an issue for open bench items exist | `test_asset.py::test_portal_user_guide_and_readme_entry_exist`; [#83](https://github.com/kipp-ing/ESPCars/issues/83), [#143](https://github.com/kipp-ing/ESPCars/issues/143) | covered |
| PS-M5-01 | One bench board identified by MAC, flashed with the PS-M4-01 config; its previous image restored afterwards | bench | bench 2026-10-12, repeat |
| PS-M5-02 | PS-M2-06..10 and PS-M3-06..07 run on that board, results recorded | bench | bench 2026-10-12, repeat |

### M6 — v1.5

| ID | criterion | evidence | status |
|---|---|---|---|
| PS-M6-01 | The limits and `expert` of §4.3: accepted on the right kind, rejected on the wrong one | `test_daumen.py::test_sensor_value_limit_rejections`, `::test_binary_value_rejects_numeric_limits_and_text_rejects_all`, `::test_binary_value_accepts_warn_when_and_bad_when`, `::test_full_v15_config_validates`, `::test_defaults_lang_en_expert_false_on_demand_false`; `test_review_b2.py::test_limit_must_fit_finite_float32`, `::test_finite_float32_limits_accepted` | covered |
| PS-M6-02 | `confirm`, `group` (§4.7) and PTL-ACT-14 | as there; `test_daumen.py::test_confirm_only_hold_and_group_non_empty` | covered |
| PS-M6-03 | `lang`, `layout.tabs` and `borrow` of §4.9: bad counts and unknown refs rejected with the valid list | `test_daumen.py::test_layout_rejections`, `::test_layout_accepts_empty_tabs_and_dotted_nodes`, `::test_lang_only_en_or_de`, `::test_borrow_rejects_unknown_action_and_checks_its_before`, `::test_borrow_before_select_value_must_be_an_option` | covered |
| PS-M6-04 | The injection of §4.9 into the built-in page and a `web_asset:`; a page without the token is unchanged; `<` is escaped | `test_daumen.py::test_inject_replaces_every_token_escapes_lt_and_leaves_a_tokenless_page_alone`, `::test_codegen_injects_hints_into_a_web_asset_with_the_token`, `::test_codegen_embeds_a_tokenless_web_asset_unchanged`, `::test_codegen_builtin_page_gets_the_hints_iff_it_carries_the_token`, `::test_ui_hints_json_shape`, `::test_ui_hints_defaults_are_empty` | covered |
| PS-M6-05 | `level` and the `limit` row of PTL-WIRE-5: strict bounds, `bad` over `warn`, booleans, no reading -> null, evidence, worst wins, first-in-order tie | `test_portal_limits.cpp: portal_level_is_null_without_limits_and_without_a_reading`, `portal_level_above_and_below_are_strict`, `portal_level_bad_beats_warn_and_a_one_sided_limit_works`, `portal_level_boolean_bad_when_then_warn_when`, `portal_value_emits_level_after_the_v2_keys`, `portal_limit_degrades_the_node_with_value_level_reading_and_bound_evidence`, `portal_limit_worst_value_wins_and_a_tie_goes_to_the_first`, `portal_limit_evidence_bound_uses_the_shortest_decimals_and_bool_uses_when` | covered; board part in #83 |
| PS-M6-06 | The precedence of PTL-WIRE-5 with `not_requested` (quiet child, normal after the first reading) | `test_portal_limits.cpp: portal_precedence_limit_beats_stale`, `portal_precedence_entities_unavailable_beats_limit`, `portal_precedence_unknown_when_and_absent_beat_limit`, `portal_on_demand_node_without_any_reading_is_unknown_not_requested_and_quiet`, `portal_not_requested_child_is_left_out_of_a_parents_child_degraded_evidence`, `portal_on_demand_node_derives_normally_after_the_first_reading`, `portal_absent_beats_not_requested` | covered |
| PS-M6-07 | `switch_off` (§4.6): evidence with and without an action, values still emitted, `seq` advances on a switch change | `test_portal_limits.cpp: portal_switch_off_absent_with_action_evidence_and_values_still_emitted`, `portal_switch_off_without_an_action_has_empty_evidence`, `portal_fingerprint_follows_an_absent_when_verdict`; `test_daumen.py::test_switch_off_defaults_absent_to_switched_off_and_keeps_values`, `::test_codegen_limits_are_static_const_and_switch_off_carries_the_action_evidence` | covered; board part in #83 |
| PS-M6-08 | PTL-SCH-6 | `test_wire_v15.py` | covered |
| PS-M6-09 | The compile fixture carries every v1.5 key; static RAM before and after recorded | `test.esp32-c6-idf.yaml`; `test_config_full.py::test_compile_fixture_exercises_every_v15_key`; numbers in [#83](https://github.com/kipp-ing/ESPCars/issues/83) | covered |

---

## 10. Decisions

| # | question | decision |
|---|---|---|
| D1 | Is a busy POST (409) recorded in the tree? | no: the running result stays visible |
| D2 | Does viewing need a login? | no: `auth:` guards only the POST route and is required with actions |
| D3 | Who owns `/` while the AP is up? | the portal; the WiFi setup page stays at `/wifi` (§6.3) |
| D4 | Own httpd? | no, `web_server_base`; reconsider only if PS-M2-06 or PS-M2-07 fails on a board and cannot be fixed inside the handler |

---

## 11. Change process

A behaviour change lands here in the same PR as its code and tests, naming the IDs it touches. IDs are never
reused.

---

## 12. Traceability

Python tests are in `tests/portal/`, host tests (named as the harness prints them) in `tests/host/`, compile
fixtures in `tests/components/portal/` (all in the CI matrix; they prove generation and compilation, not
behaviour).

- `test_portal_core.cpp`, `test_portal_actions.cpp`, `test_portal_limits.cpp` and `test_portal_review_b2.cpp`
  run the freestanding core.
- `test_glue_portal.cpp` runs the real `portal.h`/`portal.cpp` against `portal_stubs.h`; it is built twice more
  as `test_glue_portal_no_ap.cpp` (without `USE_CAPTIVE_PORTAL`) and `test_glue_portal_no_auth.cpp` (without
  `USE_WEBSERVER_AUTH`). The stub's `authenticate()` checks no Digest arithmetic.
- `test_handler_rules.py` and parts of `test_asset.py` are static (grep) checks. `test_page_actions.py` and
  `test_page_core.py` skip without `node`.
- Bench steps are in `tests/portal/BENCH.md`; open work is in
  [#83](https://github.com/kipp-ing/ESPCars/issues/83) (v1.5),
  [#137](https://github.com/kipp-ing/ESPCars/issues/137) (review rows) and
  [#143](https://github.com/kipp-ing/ESPCars/issues/143) (merged fixes).

| ID | tests | status |
|---|---|---|
| PTL-ACT-1 | `test_schema.py::test_zero_entity_keys_is_rejected`, `::test_two_entity_keys_is_rejected`, `::test_each_control_type_is_accepted`; `test_config_full.py::test_action_bound_to_a_missing_entity_is_rejected`, `::test_action_bound_to_the_wrong_domain_is_rejected`; `test_codegen.py::test_actions_storage_follows_declared_actions`; `test_portal_actions.cpp: actions_ps_m3_02_post_route_is_not_claimed_without_actions` | covered |
| PTL-ACT-2 | `test_glue_portal.cpp: portal_s4_declared_controls_dispatch_once_on_loop` | covered |
| PTL-ACT-3 | `test_asset.py::test_entity_calls_are_not_made_from_the_request_handler` (static); `test_glue_portal.cpp: portal_s4_declared_controls_dispatch_once_on_loop` | covered |
| PTL-ACT-4 | `test_portal_actions.cpp: actions_ps_m3_04_busy_is_409_and_not_recorded`; `test_glue_portal.cpp: portal_b2_form_nul_preserves_busy_result`, `portal_s4_busy_preserves_first_command_and_calls_once`, `portal_s4_contended_loop_defers_pending_command_as_is`, `portal_s4_disable_while_pending_overwrites_running_as_is` | covered |
| PTL-ACT-5 | `test_origin_guard.py::test_portal_origin_policy_before_dispatch_and_body` | covered |
| PTL-ACT-6 | `test_glue_portal.cpp: portal_s4_action_route_requires_digest`, `portal_s4_auth_precedes_unknown_route_as_is`, `portal_s4_actions_without_auth_are_refused`, `portal_s4_digest_replay_is_refused`, `portal_digest_mismatched_uri_is_refused_before_authentication`, `portal_digest_nonce_count_must_increase_and_failed_auth_does_not_consume_it`, `portal_digest_unknown_expired_and_evicted_nonces_are_refused`, `portal_digest_malformed_or_ambiguous_replay_fields_are_refused`, `portal_digest_refused_nonce_with_valid_credentials_is_marked_stale`, `portal_digest_refusals_log_their_reason`, `portal_digest_new_challenges_prefer_expired_and_unused_slots`, `portal_digest_uri_binds_the_query_string`; `test_glue_portal_no_auth.cpp: portal_s4_build_without_auth_support_refuses_actions` | **GAP (bench)**: Digest round trip and replay against the real `web_server_idf` (host stubs do no MD5) |
| PTL-ACT-7 | `test_portal_actions.cpp: actions_ps_m2_05_malformed_action_paths_are_not_claimed`; `test_glue_portal.cpp: portal_s4_unknown_actions_leave_tree_and_sequence_unchanged` | covered |
| PTL-ACT-8 | `test_handler_rules.py::test_action_route_answers_503_without_recording_on_lock_timeout` (static); `test_glue_portal.cpp: portal_s4_mutex_timeout_records_nothing`, `portal_request_timeout_rejects_late_generation_and_recovers`; `test_page_actions.py::test_action_post_retries_only_on_503_and_is_bounded` | covered |
| PTL-ACT-9 | `test_portal_actions.cpp: actions_ps_m3_04_switch_json_accepts_bool`, `actions_ps_m3_04_wrong_json_type_is_400_wrong_type`, `actions_ps_m3_04_unparseable_or_missing_value_is_400_invalid_body`, `actions_ps_m3_04_button_accepts_empty_and_empty_object`, `actions_ps_m3_04_number_range_and_non_finite`, `actions_ps_m3_04_select_unknown_option_is_422`, `actions_ps_m3_04_body_over_256_bytes_is_400_body_too_large`, `actions_ps_m3_04_disabled_is_409_recorded_disabled`, `actions_ps_m3_04_busy_is_409_and_not_recorded`, `actions_ps_m3_04_form_body_per_control`, `actions_ps_m3_04_evaluation_has_no_side_effect_on_the_sample`; `test_glue_portal.cpp: portal_s4_button_refuses_nonempty_objects_and_forms`; `test_portal_actions.cpp: actions_json_surrogate_pairs_decode_and_lone_halves_refuse`, `actions_json_skipped_literals_are_case_sensitive` | covered |
| PTL-ACT-10 | `test_portal_review_b2.cpp: portal_b2_json_nul_cannot_alias_key_or_select_option`, `portal_b2_oversized_utf8_request_does_not_echo_a_partial_character`, `portal_b2_form_decoder_rejects_nul_and_overflow_without_a_prefix`; `test_glue_portal.cpp: portal_b2_decoded_form_nul_cannot_alias_select_option` | covered |
| PTL-ACT-11 | `test_glue_portal.cpp: portal_b2_dynamic_select_overflow_is_disabled_without_partial_utf8`, `portal_b2_select_exact_byte_capacity_preserved`, `portal_b2_dynamic_select_state_overflow_is_unavailable`, `portal_s4_number_nan_is_disabled_with_reason`; `test_portal_actions.cpp: actions_ps_m3_03_select_and_number_without_state_are_disabled_entity_unavailable`, `actions_ps_m3_03_switch_and_button_are_always_enabled` | covered |
| PTL-ACT-12 | `test_portal_actions.cpp: actions_ps_m3_03_result_is_emitted_per_5_5`, `actions_ps_m3_05_fingerprint_follows_value_enabled_result_but_not_age`; `test_glue_portal.cpp: portal_b2_decoded_form_nul_cannot_alias_select_option`, `portal_s4_post_response_matches_next_snapshot`, `portal_s4_entity_ignored_call_still_reports_applied_as_is`, `portal_sample_precedes_pending_action_in_the_same_pass` | covered |
| PTL-ACT-13 | `test_daumen.py::test_ui_hints_json_shape`, `::test_codegen_injects_hints_into_a_web_asset_with_the_token`; `test_codegen.py::test_action_calls_ignore_page_only_hints` | covered |
| PTL-ACT-14 | `test_daumen.py::test_before_accepts_and_types_select_number_switch`, `::test_before_rejections`, `::test_before_on_itself_is_rejected`, `::test_unknown_ref_error_lists_the_valid_ones`, `::test_before_select_value_must_be_an_option`, `::test_before_number_value_must_be_in_range`, `::test_borrow_before_select_value_must_be_an_option` | covered |
| PTL-ACT-15 | `test_page_actions.py::test_failed_prerequisite_aborts_main_action_with_visible_error`, `::test_prerequisites_complete_in_order_before_main_action` | covered |
| PTL-ACT-16 | `test_handler_rules.py::test_shutdown_destroys_nothing_the_httpd_task_uses`, `::test_mutex_is_created_once_and_never_deleted_anywhere`, `::test_post_body_state_is_reset_per_request` (static), `test_glue_portal.cpp: portal_aborted_upload_cannot_supply_a_reused_request` | **GAP (bench)**: POST loop across an OTA/restart without a crash |
| PTL-ACT-17 | `test_page_actions.py::test_unanswered_action_post_ends_in_an_error_and_is_not_resent` | covered |
| PTL-V-1 | `tests/test_platform_limits.py::test_platform_rejected` (parametrized over `portal`) | covered |
| PTL-V-2 | `test_config_full.py::test_portal_with_web_server_is_rejected`, `::test_portal_without_web_server_loads_with_captive_portal_and_ap`; `test_codegen.py::test_web_server_base_is_loaded_and_web_server_is_not` | covered |
| PTL-V-3 | `test_schema.py::test_ota_wedging_ports_are_rejected`, `::test_in_range_ports_are_accepted`, `::test_out_of_range_ports_are_rejected`; `test_codegen.py::test_port_reaches_web_server_base`, `::test_default_port_is_80` | covered |
| PTL-V-4 | `test_config_full.py::test_missing_web_asset_is_rejected_naming_the_path`, `::test_existing_web_asset_is_accepted_relative_to_the_yaml` | covered |
| PTL-V-5 | `test_schema.py::test_auth_is_required_with_actions`, `::test_auth_empty_username_or_password_is_rejected`, `::test_auth_requires_both_credentials`, `::test_protect_key_no_longer_exists`; `test_codegen.py::test_auth_emits_both_webserver_auth_defines`, `::test_no_auth_means_no_auth_defines` | covered |
| PTL-V-6 | `test_config_full.py::test_portal_registers_three_tcp_sockets` | covered |
| PTL-V-7 | `test_codegen.py::test_feature_and_sizing_defines`, `::test_sizing_defines_are_at_least_one`, `::test_text_slots_are_dense_across_nodes`; `test_review_b2.py::test_path_capacity_follows_longest_dotted_id` | covered |
| PTL-V-8 | `test_schema.py::test_duplicate_action_key_on_one_node_is_rejected`, `::test_same_action_key_on_different_nodes_is_accepted`, `::test_bad_action_key_pattern_is_rejected`, `::test_action_label_is_required_and_non_empty`, `::test_decimals_on_a_non_number_action_is_rejected`, `::test_number_decimals_range`, `::test_empty_actions_list_is_rejected`; `test_review_b2.py::test_select_option_capacity_rejected`, `::test_select_option_capacity_accepted` | covered |
| PTL-WIRE-1 | `test_envelope_parity.py::test_core_output_is_byte_identical_to_the_golden_fixture`, `::test_envelope_wire_basics_in_every_fixture`, `::test_narrowed_fixture_carries_path_and_ancestor_role_before_tree`; `test_portal_core.cpp: write_envelope_ancestor_role_emission_order_is_path_then_ancestor_role_then_tree`, `write_envelope_full_envelope_emits_neither_path_nor_ancestor_role` | covered |
| PTL-WIRE-2 | `test_portal_core.cpp: fingerprint_is_unchanged_when_only_age_advances_within_budget`, `fingerprint_republished_unchanged_value_does_not_change_fingerprint_even_though_age_resets`, `fingerprint_changes_when_a_reading_changes`, `fingerprint_changes_when_age_crosses_the_stale_threshold`; `test_portal_actions.cpp: actions_ps_m3_05_fingerprint_follows_value_enabled_result_but_not_age`, `actions_ps_m3_05_number_and_select_state_change_the_fingerprint`, `actions_ps_m2_13_a_change_in_links_advances_the_fingerprint`; `test_portal_limits.cpp: portal_fingerprint_follows_an_absent_when_verdict`; `test_glue_portal.cpp: portal_b2_link_count_is_frozen_until_the_next_request`, `portal_s4_sequence_wraps_to_one`, `portal_sequence_changes_for_sampled_staleness_but_not_unseen_flips` | covered |
| PTL-WIRE-3 | `test_portal_core.cpp: write_envelope_series_legend_is_null_when_no_node_carries_a_series`, `write_envelope_series_legend_is_the_full_closed_object_when_a_series_is_present`, `write_envelope_series_legend_is_present_even_when_the_only_series_is_fully_unbound`, `write_envelope_path_narrowing_onto_a_subtree_without_series_yields_null_legend`, `write_envelope_path_narrowing_onto_the_series_bearing_node_yields_the_legend`, `write_envelope_path_narrowing_onto_an_ancestor_of_the_series_bearing_node_yields_the_legend`, `case15_series_legend_is_null_when_every_series_carrying_node_is_absent` | covered |
| PTL-WIRE-4 | `test_envelope_parity.py::test_no_identity_fixture_follows_5_2`; `test_wire_schema.py::test_no_identity_envelope_is_valid_when_consistent` | covered |
| PTL-WIRE-5 | `test_portal_core.cpp: resolve_*`, `write_envelope_never_emits_state_down_and_reports_unknown_no_rail_instrument`; `test_portal_limits.cpp: portal_precedence_*`, `portal_on_demand_*`, `portal_absent_beats_not_requested` | covered |
| PTL-WIRE-6 | `test_portal_review_b2.cpp: portal_b2_large_finite_numbers_keep_magnitude`, `portal_b2_nonfinite_series_are_sna_without_float_to_int_cast`; `test_portal_limits.cpp: portal_value_emits_level_after_the_v2_keys`, `portal_level_is_null_without_limits_and_without_a_reading`; `test_portal_core.cpp: write_envelope_boolean_true_renders_as_json_true_with_null_raw`, `write_envelope_never_published_value_is_sna_null_value_not_available`; `test_glue_portal.cpp: portal_empty_text_is_not_available`, `portal_publish_after_loop_start_is_not_stale`, `portal_binary_sensor_age_counts_from_first_publish_and_republish`; `test_portal_core.cpp: resolve_empty_text_is_degraded_unless_unknown_when_matches_it` | covered |
| PTL-WIRE-7 | `test_portal_actions.cpp: actions_ps_m3_03_switch_entry_matches_spec_5_4_exactly`, `actions_ps_m3_03_button_has_null_body_and_null_value`, `actions_ps_m3_03_select_carries_options_and_string_value`, `actions_ps_m3_03_number_carries_min_max_step_unit_with_decimals`; `test_envelope_parity.py::test_actions_fixture_has_the_spec_key_order_and_values`, `::test_actions_scenario_matches_the_reviewed_golden` | covered |
| PTL-WIRE-8 | `test_portal_actions.cpp: actions_ps_m3_03_result_is_emitted_per_5_5`, `actions_ps_m3_03_running_and_refused_results_have_a_why_object`, `actions_ps_m3_03_every_refusal_code_has_its_wire_name`; `test_wire_schema.py::test_results_are_valid`, `::test_every_refusal_code_is_accepted` | covered |
| PTL-SCH-1 | `test_wire_schema.py::test_validate_never_raises_on_garbage`, `::test_validate_never_raises_on_mangled_valid_envelopes`, `::test_cli_exit_codes`, `::test_cli_quiet_suppresses_ok_lines` | covered |
| PTL-SCH-2 | `test_wire_schema.py::test_key_sets_are_closed`, `::test_rule_has_a_rejecting_case` | covered |
| PTL-SCH-3 | `test_wire_schema.py::test_older_v2_envelopes_pass`, `::test_v2_only_states_remain_valid_where_their_rules_hold`, `::test_action_without_extension_keys_is_valid`; `test_wire_v15.py::test_an_envelope_without_level_still_passes` | covered |
| PTL-SCH-4 | `test_wire_schema.py::test_key_order_is_not_checked` | covered |
| PTL-SCH-5 | `test_wire_schema.py::test_rule_has_a_rejecting_case`, `::test_action_rule_has_a_rejecting_case`, `::test_links_rejecting_cases`, `::test_each_control_entry_is_valid` | covered |
| PTL-SCH-6 | `test_wire_v15.py` (all 13 tests) | covered |
| PTL-HTTP-1 | `test_portal_actions.cpp: actions_ps_m2_05_match_route_claims_exactly_the_three_routes`, `actions_ps_m2_05_malformed_action_paths_are_not_claimed`, `actions_ps_m2_05_ap_inactive_matcher_is_unchanged_by_the_ap_flag_default` | covered |
| PTL-HTTP-2 | `test_glue_portal.cpp: portal_s4_frontend_headers_and_bytes` | covered |
| PTL-HTTP-3 | `test_portal_core.cpp: parse_after_accepts_zero_and_uint32_max`, `parse_after_rejects_overflow_by_exactly_one`, `parse_after_rejects_empty_string`, `parse_after_rejects_trailing_garbage`, `parse_after_rejects_a_minus_sign`, `parse_after_rejects_a_leading_plus_sign`; `test_portal_actions.cpp: actions_ps_m2_08_parse_after_accepts_only_decimal_uint32`; `test_glue_portal.cpp: portal_b2_configured_long_paths_with_after_are_served`, `portal_s4_state_query_errors_and_path_precedence`, `portal_state_errors_apply_in_order_503_400_404` | covered |
| PTL-HTTP-4 | `test_portal_core.cpp: has_node_true_for_a_known_deep_path`, `has_node_false_for_an_unknown_path`, `has_node_false_for_the_empty_string`, `has_node_is_case_sensitive`; `test_glue_portal.cpp: portal_s4_state_query_errors_and_path_precedence`, `portal_state_errors_apply_in_order_503_400_404` | covered |
| PTL-HTTP-5 | `test_handler_rules.py::test_state_route_503_when_the_snapshot_cannot_be_taken` (static); `test_glue_portal.cpp: portal_s4_mutex_timeout_records_nothing`, `portal_request_timeout_rejects_late_generation_and_recovers`, `portal_state_errors_apply_in_order_503_400_404` | covered |
| PTL-HTTP-6 | `test_portal_core.cpp: chunkwriter_*`, `write_envelope_of_a_large_tree_spans_multiple_chunk_boundaries`, `write_envelope_propagates_a_flush_failure`; `test_envelope_parity.py::test_large_scenario_crosses_the_4096_byte_frame_boundary`; `test_glue_portal.cpp: portal_b2_absence_snapshot_is_frozen_from_main_loop`, `portal_b2_link_count_is_frozen_until_the_next_request` | covered |
| PTL-AP-1 | `test_portal_actions.cpp: actions_ps_m2_05_ap_inactive_matcher_is_unchanged_by_the_ap_flag_default`; `test_glue_portal_no_ap.cpp: portal_s4_without_captive_portal_never_redirects_or_links`; `test_codegen.py::test_minimal_compile_fixture_has_no_captive_portal` | covered |
| PTL-AP-2 | `test_portal_actions.cpp: actions_ps_m2_05_ap_active_claims_the_three_routes_plus_every_other_get_as_redirect`, `actions_ps_m2_12_post_is_never_redirected_and_the_action_route_keeps_working_in_ap_mode`; `test_glue_portal.cpp: portal_s4_ap_redirect_response` | covered |
| PTL-AP-3 | `test_portal_actions.cpp: actions_ps_m2_13_links_empty_without_ap_and_wifi_entry_with_ap`, `actions_ps_m2_13_links_precede_path_and_tree_when_narrowed`, `actions_ps_m2_13_a_change_in_links_advances_the_fingerprint`; `test_glue_portal.cpp: portal_b2_link_count_is_frozen_until_the_next_request`; `test_wire_schema.py::test_links_empty_and_wifi_entry_are_valid`, `::test_links_rejecting_cases` | covered |
