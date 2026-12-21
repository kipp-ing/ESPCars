# `portal` — specification v1

One self-describing state tree per device, served as one web page plus a JSON API from
ESPHome's shared `web_server_base`, with optional controls (actions) and an optional login
that guards only those controls.

This document is the contract between implementer and tester. Behaviour that is not here is
not required; behaviour that contradicts it is a bug in one of the two, and the spec owner
decides which (see §11).

**Status:** v1.5, 2026-10-14 (v1.1: access model and AP behaviour decided, §6, §6.3, §10;
v1.2: provider body contract §4.6, number traits non-null §5.4, validator contract §5.6;
v1.3: rejections outside the portal and 503 §6.2, shutdown rule §6.2, kind views §7;
v1.4: page repaint hold and local clocks §7, from the bench;
v1.5: UI hints injected into the page §4.9, value limits and `level` §4.3/§5.3, `on_demand` /
`not_requested` §4.1/§5.3, the built-in absent provider `switch_off` §4.6, derivation
precedence §5.3, validator rules §5.6). Origin: the `webui_node` component of a private bench-simulator
project (wire format `schema_version: 2`), lifted here and made vehicle-neutral. Nothing in
this repository may name that project, its boards, MACs, IPs or captures
(`script/check_no_private_data.py`, `docs/CONVENTIONS.md`).

---

## 1. Goals and non-goals

**Goals**

- G1 One generic ESPHome external component, `components/portal/`, that serves a declared
  tree of nodes (values, series, children, actions) at `GET /api/v1/state` and a single
  embedded HTML page at `GET /`.
- G2 Wire format of `/api/v1/state` stays compatible with `schema_version: 2` consumers:
  every key and every rule of §5 that existed before still holds; new information is added
  only as new keys: inside `actions[]` entries, the envelope's `links` and a value's `level`
  (all ignored by a consumer that does not know them).
- G3 Vehicle-neutral: nothing in the component, the asset or its tests names a specific
  vehicle, board or bench. Position (`owns`) is declared in YAML, never derived from which
  components are compiled.
- G4 One httpd per device: the portal is an `AsyncWebHandler` on `web_server_base`, shared
  with `captive_portal` (§8).
- G5 Actions: a node may carry controls bound to ESPHome `switch`, `button`, `select` and
  `number` entities. Actions exist only when declared in YAML (nothing is controllable by
  default), and every invocation resolves into the tree (accepted / refused / running, with
  reason and age).
- G6 The device can never be locked out by its own configuration: viewing (`/`,
  `/api/v1/state`) never needs a login, and `auth:` is required for actions and guards only those writes (§6).

**Non-goals (v1)**

- Peer mounting (`peers` stays `[]`), runtime roles, live CAN frame views.
- Any built-in data provider for series, and any absence provider beyond `switch_off` (§4.6).
- Arduino or non-ESP32 targets.

---

## 2. File ownership (three agents, one worktree)

| owner | paths |
|---|---|
| implementer | `components/portal/**` (Python, C++, `index.html`) |
| tester | `tests/portal/**`, `tests/host/*portal*`, `tests/components/portal/**`, `script/portal_schema.py`, `tests/host/Makefile` (include path only), `.github/workflows/ci.yml` (compile-matrix entries only) |
| spec owner | `docs/portal-spec.md`, `docs/**` for the portal, `README.md` component list, the `portal` GitHub issues |

Commit only your own paths: `git commit <paths>`; never `git add -A` / `git commit -a`.
Questions go to the team board; behaviour changes land here first (§11).

---

## 3. Component layout

```
components/portal/
  __init__.py      config schema, final validation, codegen, provider registry
  portal.h/.cpp    ESPHome binding: AsyncWebHandler, sampling, actions queue
  portal_core.h    freestanding core: <cstddef>, <cstdint>, <cstring> only, no ESPHome/IDF,
                   no allocation. Resolver, ChunkWriter, envelope emitter, fingerprint,
                   action-body parser, action-result emitter. Namespace esphome::portal::core
  index.html       the built-in page (gzipped into flash at codegen)
```

The freestanding core is what the host tests compile (`make -C tests/host`). Everything the
host can test (JSON shape, state derivation, request parsing, action validation, result
emission, fingerprint) lives in `portal_core.h`; `portal.cpp` only binds entities and HTTP.

---

## 4. YAML surface

```yaml
portal:
  id: portal                   # optional
  port: 80                     # optional, default 80; sets web_server_base's port
  build: "demo-1"              # required, string -> served_by.build
  board: demo                  # optional identity (all three or the identity is "unknown")
  node_id: 0x0A                # optional; int or int-string, normalised to "0xA"
  mac: "02:00:00:00:00:01"     # optional; 6 hex octets, normalised upper-case
  owns: [vehicle]              # optional list of node ids (see 4.2)
  root_label: Vehicle          # optional, default "Vehicle"; label of the synthetic root
  text_max: 48                 # optional 16..256, default 48; text value cap in bytes
  submodule_size: 12           # optional int >= 1; required iff any node declares submodule_position
  web_asset: my_page.html      # optional path (relative to the YAML); replaces index.html
  lang: en                     # optional en (default) | de; page render texts only (4.9)
  layout:                      # optional; static UI hints for the page (4.9)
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
| `role` / `roles_available` | identifier (at most 39 bytes) / list of such identifiers | `role` requires a non-empty `roles_available` containing it |
| `absent` | why-code | optional; node is `absent` with this code |
| `absent_when` | `{provider, source, <provider args>}` | requires `absent`; provider from the registry (4.6) |
| `unknown_when` | `{value, equals, why}` | `value` must be one of this node's own value keys bound to a `text_sensor`; not combinable with `children` |
| `trust_from` | value key | must be one of this node's own value keys bound to a `text_sensor` |
| `submodule_position` | int >= 1 | optional; unique across the whole tree |
| `on_demand` | bool, default false | the node's values are only published when asked for (5.3 `not_requested`); requires `values` |
| `borrow` | list of `{action, before?}` | optional, UI hint only (4.9): render another node's action on this node's page |

Node ids are dotted paths: a top-level node's id is its `segment`, a child's id is
`<parent id>.<segment>`. The synthetic root has id `car`, kind `car`, label `root_label`
(id and kind stay `car` for wire compatibility; the root's children carry bare ids).
The top-level segment `car` is reserved; a nested `car` segment is allowed because its dotted
ID differs. All node IDs and each node's own value keys must be unique.

Cross-field rules (each a config error naming the node):

- `absent` without `absent_when` is exclusive with `values`, `children`, `role`,
  `unknown_when`, `series`, `actions`. With `absent_when` only `role` and `unknown_when` stay
  exclusive: a conditionally absent node keeps its values, and they still emit while it is
  absent (classification as usual), so a page can show them as "off" with the reason.
- `absent_when` requires `absent`, unless the provider declares a default why-code
  (`switch_off`: `switched_off`, 4.6); then `absent` may be omitted and is filled in.
- `on_demand: true` without `values` is an error (a node with nothing to publish would be
  `not_requested` for ever).
- The evidence-gated why-codes `never_announced`, `no_transfer`, `crc_fail`,
  `negative_response` are refused in `unknown_when.why`, and in `absent` unless the chosen
  `absent_when` provider declares evidence for exactly that code.
- A series `key` must not equal one of the node's own value keys; an action `key` must not
  equal another action key on the same node.
- A node with any `binary_sensor` value may not declare a positive `budget_ms`.

### 4.2 `owns`

- Each entry must be the id of a node in `tree` -> else error
  `owns entry 'x' names no node in 'tree'`.
- No duplicates -> else error.
- If `board`, `node_id` and `mac` are all set, `owns` must be non-empty -> else error
  (an identity with `served_by.state: ok` must own something).
- `owns` is never derived from compiled components. `served_by.components` is still the
  sorted list of top-level component keys of the config, minus `substitutions`, `packages`,
  `esphome`, `external_components`; it is informational only.
- With an incomplete identity, `served_by.owns` is emitted as `[]` whatever YAML says (wire
  rule, §5.2).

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

Limits (`warn`, `bad`, `warn_when`, `bad_when`) drive the value's `level` (5.3). Numeric:
`below: x` matches a reading `< x`, `above: x` a reading `> x`; `bad` is checked before `warn`.
Boolean: `bad_when: b` matches a reading `== b`, then `warn_when`. Limits on a `text_sensor`
value, numeric limits on a `binary_sensor` value and `*_when` on a `sensor` value are config
errors. Numeric bounds must be finite and fit float32 (maximum magnitude
3.4028234663852886e38; a nonzero bound must not round to zero). The limits are compiled into
flash as one constant table (one small struct per limited value); a value names its row by a 16-bit slot that sits in existing struct padding, so limits
cost no heap and nothing per request.

### 4.4 Budget derivation

Explicit `budget_ms` (int or null) wins. Otherwise: no own values, or any own value without
`cadence_ms` -> null; else `3 * max(cadence_ms)`. The resolved value is written back into the
validated config (visible in `esphome config` output). A derived budget above 4294967295 ms is
a config error; an explicit valid budget or null still overrides derivation. A component-level
`budget_ms` is a config error with an explanatory message.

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

Without a provider every element is a hole. `pack_index_base` (wire) derivation, written back
as `resolved_pack_index_base`: walk from the series' node upward to the nearest node
declaring `submodule_position` (itself included). None found -> null. Found and
`index_frame == submodule_cell` -> `(position - 1) * submodule_size + index_base`. Found and
`index_frame` null -> config error (an unnamed frame never gets an offset). Found and any
other frame -> null. Two nodes with the same `submodule_position` -> config error. A
`submodule_position` without top-level `submodule_size` -> config error. A derived
`pack_index_base` above 2147483647 is a config error.

### 4.6 Provider registry

`components/portal/__init__.py` exposes:

```python
register_absent_provider(name, *, args: dict[str, validator], source_type: MockObjClass,
                         body: str, evidence: str | None = None, for_why: tuple[str, ...] = (),
                         default_why: str | None = None)
register_series_provider(name, *, args: dict[str, validator], source_type: MockObjClass,
                         body: str)
```

Another external component calls these at import time to add providers. The portal ships
exactly one provider of its own, `switch_off` (below). Unknown provider -> error listing the registered names. Missing/extra
provider args -> error. `source` is `cv.use_id(source_type)`. Codegen emits one thunk per
distinct (provider, args) into `main.cpp` via `cg.add_global`, named deterministically
(`portal_prov_<provider>_<argletter><value>...`), deduplicated within one build.

**`body` contract (public: other components write these).** `body` is C++ statement text,
the body of a function returning `bool`. Before emission it is expanded with Python
`str.format(**args)`, where `args` maps each declared arg name to its **validated** value
(after the arg's validator ran), so `{name}` inserts that value; a literal `{` or `}` in the
C++ text must be written `{{` / `}}`. No other placeholder exists; an unknown placeholder is a
`KeyError` at codegen, which the registering component's tests must catch. Names in scope
inside `body`:

| provider kind | thunk signature | in scope |
|---|---|---|
| absent | `bool f(void *ctx)` | `source`: `<source_type> *` cast from `ctx`, **may be `nullptr`**; return `true` = absent (a null `source` must yield `true`) |
| series | `bool f(void *ctx, uint16_t index, esphome::portal::core::SeriesElement *out)` | `source`: `<source_type> *`, never `nullptr` (the thunk returns `false` before `body` when it is); `index`: zero-based ordinal within the series; `out`: element to fill (`cls` in `r s i -`, `has_value`, `value`); return `false` = hole |

The thunk text is emitted after `#include "esphome.h"`, so every compiled component's
headers are visible; the portal includes nothing of the provider's component.

**Built-in absent provider `switch_off`** (generic, no extra args, `source`: a `switch` id):

```yaml
- segment: monitor
  values: [ ... ]                       # kept, see 4.1
  absent_when: {provider: switch_off, source: monitor_switch}
  # absent: switched_off                # optional, this is the default
```

- Absence predicates run on the main loop. Each HTTP response uses the verdict and AP link count
  frozen in its requested sample. No HTTP request reads the switch entity's live state.
- The node is `absent` while the switch is off (or the switch is missing), `why.code`
  `switched_off` (the provider's default why-code; any other non-gated code may be declared).
- `why.evidence` is `{"action": "<node id>/<key>"}`: the first action in the tree (pre-order,
  YAML order) whose `switch:` is that same entity, resolved at codegen. No such action ->
  `evidence: {}`. This lets a page put the switch next to the cause.
- The switch's state is part of the fingerprint (5.1), so turning it advances `seq`.

### 4.7 Action

```yaml
actions:
  - key: logging            # [a-z][a-z0-9_]*, unique per node
    label: Logging          # non-empty
    switch: logging_switch  # exactly one of switch / button / select / number
  - key: restart
    label: Restart
    button: restart_button
  - key: mode
    label: Mode
    select: mode_select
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

- Exactly one entity key -> else error `an action needs exactly one of ...`.
- `decimals` on a non-number action -> error.
- Actions require `auth:`. A config without it is rejected with instructions to add nonempty
  `username` and `password` under `portal.auth`, or remove all `actions:` entries.
  Viewing remains public. Keep the device on a protected network: Digest over plain HTTP
  is not a guard against someone on the same network (§6).
- A domain's control code compiles only when that domain exists in the build
  (`USE_SWITCH`, `USE_BUTTON`, `USE_SELECT`, `USE_NUMBER`).
- The portal never changes an entity's own state logic (`restore_mode`, optimistic, etc.).
- `confirm`, `group` and `before` are UI hints (4.9). They never change what the device does
  with a POST: a client that ignores them gets the plain action.
- `before[]`: each entry is `{action: <ref>, value: <v>}`. `<ref>` is `<node id>/<key>` of a
  `select`, `number` or `switch` action anywhere in the tree (not the action itself). `value`
  must fit the control: select a string, number a float, switch a bool. Where the target
  entity's config is known at config time, the value is checked against it too: a select's
  `options`, a number's `min_value`/`max_value`. Any mismatch is a config error naming the ref.
  The built-in page waits for each prerequisite's `accepted` result before sending the next
  prerequisite or main action. A refusal, missing/invalid result, HTTP/network/JSON failure,
  or failure to confirm completion within four seconds aborts the sequence with a visible
  prerequisite error. A late response after that deadline cannot resume the sequence.

### 4.8 Component-level validation

- `cv.only_on_esp32`. Depends on `network`; auto-loads `web_server_base`.
- `web_server:` in the same config -> error: both serve `/` on the one `web_server_base`
  and `web_server`'s auth defines/credentials would govern the portal's. The portal replaces
  `web_server`.
- `port` 32767 and 65535 -> error (they wedge `httpd_stop()`).
- `web_asset` file missing -> error naming the path.
- `auth:` present with an empty `username` or `password` -> error (a half-configured login
  is caught at build time, never on the device). `auth:` has no other keys; `protect:` does
  not exist.
- Consumes 3 TCP sockets (`socket.consume_sockets(3, "portal")`); the listening socket is
  `web_server_base`'s.
- Sizing defines from Python: `PORTAL_MAX_NODES` (tree nodes + root), `PORTAL_MAX_VALUES`,
  `PORTAL_MAX_ACTIONS`, `PORTAL_TEXT_MAX` (each >= 1). `PORTAL_TEXT_VALUES` counts only values
  bound to text sensors and may be zero. Each text value has one `PORTAL_TEXT_MAX`-byte slot.
  Codegen emits `USE_PORTAL`, plus `USE_WEBSERVER_AUTH` and `USE_WEBSERVER_AUTH_DIGEST` with
  `auth:`.

### 4.9 UI hints (static, injected into the page at codegen)

The page-only keys (`lang`, `layout`, value `expert` and limits, action `confirm` / `group` /
`before`, node `borrow`) become one JSON object that codegen writes **into the page source**
before it is gzipped: every occurrence of the literal token `/*PORTAL_UI*/null` in the page
(built-in `index.html` or `web_asset:`) is replaced by the JSON. A page reads it as
`const UI = /*PORTAL_UI*/null;` (null = no hints, use defaults). A page without the token
(an older custom page) is embedded byte for byte as before. The hints cost flash only, no heap
and no bytes per request; the device never reads them back.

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

- All five top-level keys are always present. `lang` is `en` or `de`. `tabs` is `[]` when
  `layout` is omitted (the page then makes one tab per root node).
- `values` / `actions` carry an entry only for a value / action that sets at least one hint,
  and inside it only the keys that are set (`expert` only when true). Numbers that are whole
  are written as integers. `borrow` carries an entry per node that declares `borrow:`.
- Refs: a value ref and an action ref are `<node id>/<key>`, node id the dotted id the state
  JSON uses. Codegen validates every ref: an unknown ref is a config error listing the valid
  ones.
- JSON is compact, UTF-8, and every `<` is written `\u003c`, so no string can close the
  `<script>` element it lands in.

`layout`:

| key | rule |
|---|---|
| `tabs` | list of 0..5 tabs |
| tab `label` | non-empty string, required |
| tab `glance` | list of 0..4 value refs, default `[]` |
| tab `nodes` | list of node ids (dotted), default `[]` |

`borrow` (node key): a list of `{action: <action ref>, before: [...]}` (`before` optional, same
rules as the action-level `before`, 4.7). The page renders the referenced action (any control,
from any node) on this node's page and, when it is used there, first sets the `before`
entries. This is a hint only: no runtime action, no heap; the POST still goes to the referenced
action's own path. Use it instead of declaring the same select/button again per child node
(each declared action costs RAM on the device).

---

## 5. Wire format (`schema_version: 2`)

Producer: `portal_core.h`. Validator: `script/portal_schema.py` (`validate_envelope(obj) ->
list[Violation]`, CLI `script/portal_schema.py FILE...`, exit 0 iff all valid). The validator
never raises on malformed input.

### 5.1 Envelope

Keys in this order: `schema_version` (2), `seq`, `series_legend`, `served_by`, `peers` (`[]`),
`links`, then `path` and `ancestor_role` (only for `?path=`), then `tree`.

- `links` (new, additive; a consumer that does not know it ignores it): list of
  `{rel, label, href}`, all non-empty strings, `href` starting with `/`. Empty unless the AP
  is active (§6.3). A change of `links` advances `seq`. The validator treats the key as
  optional (older producers) and checks its shape when present.

- `seq` advances (wraps 0 -> 1) when the fingerprint changes. The fingerprint covers every
  value's reading and derived state (not raw ages), every `absent_when` verdict, and every
  action's emitted `value`, `enabled` and `result.state`/`result.why.code` (not
  `result.age_ms`). The httpd task computes the fingerprint for each state request and evaluated
  action POST. A transient change that reverses between requests leaves `seq` unchanged.
- `series_legend` is `{"r":"real","s":"SNA","i":"implausible","-":"not measured"}` when the
  emitted (possibly narrowed) tree carries at least one emitted series, else `null`.
- `ancestor_role` (with `path` only): nearest strict ancestor declaring a role, as
  `{node,label,role}`, or `null`.

### 5.2 `served_by`

`{board, node_id, mac, state, why, uptime_ms, build, owns, components}`. Identity complete
(all three set) -> `state: "ok"`, `why: null`, `owns` from YAML. Otherwise `board`, `node_id`,
`mac` null, `state: "unknown"`, `why.code: "no_identity"`, `owns: []`.

### 5.3 Node

Every node has exactly these keys, always present, in this order: `id`, `kind`, `label`,
`state`, `why`, `provenance`, `values`, `series`, `children`, `actions`, then `role` and
`roles_available` only when a role is declared.

- `state` in {ok, stale, degraded, refused, silent, absent, unknown} from this producer
  (`down`, `unreachable`, `incompatible` exist in the vocabulary, never emitted here).
- `why` is null iff `state` is `ok`; otherwise `{code, detail, since_ms, evidence}`.
- Derivation: own value never published / non-finite / empty text -> `degraded`
  (`entities_unavailable`); text over `text_max` -> value `degraded`; any own value older than
  a known budget (booleans excepted) -> `stale` (`stale_data`); `absent` / `absent_when` ->
  `absent`; `unknown_when` match -> `unknown`; any non-ok child upgrades an ok/stale parent to
  `degraded` (`child_degraded`, evidence `children: {id: state}`).
- `on_demand` node none of whose own values has a reading (never published since boot) ->
  `unknown`, `why.code: "not_requested"`, `evidence: {}`. Such a child does **not** upgrade
  its parent and is left out of the parent's `child_degraded` evidence. Once any own value has
  a reading, normal derivation applies.
- Any own value with `level` `warn` or `bad` -> `degraded`, `why.code: "limit"`,
  `evidence: {"value": "<key>", "level": "warn"|"bad", "reading": <reading>, "bound": {...}}`.
  The worst value wins (`bad` over `warn`), a tie goes to the first in YAML order. `reading`
  is the value as emitted (number with the value's decimals, or bool). `bound` is the limit
  that matched: `{"below": x}` or `{"above": x}` (x with the fewest decimals that represent
  it, at most 6), or `{"when": b}` for a boolean.
- **Precedence**, first match wins: `absent` (incl. `absent_when`) > `unknown_when` >
  `not_requested` > `entities_unavailable` > `limit` > `stale_data` > `child_degraded`.
- `provenance` is `null` on a strict ancestor of an owned node; otherwise
  `{origin:"local", board, node_id, age_ms, budget_ms, trust, seq}`.

Values, series, provenance and transport rules are exactly those of `schema_version: 2`:
`value` null iff `classification` is `sna`; booleans have `raw: null`; series carry
`key,label,unit,index_base,index(null),index_frame,values,class,pack_index_base`; an absent
node carries `series: null`.

Value entry (extended, additive): after the v2 keys (`key, label, unit, value, raw, raw_hex,
classification, state, why`) comes `level`: `"ok"`, `"warn"`, `"bad"`, or `null` when the value
declares no limits or has no reading (`classification: sna`). Finite numbers retain their
magnitude even when the decimal-scaled integer exceeds uint64; there is no saturation. Non-finite
numeric values remain absent/SNA with `value: null`; a non-finite real/interpolated series
reading becomes SNA (`s`, null), never a float-to-integer cast. `level` never changes the value's
own `state`/`why` (they keep their v2 meaning); it feeds the node's derivation above.

### 5.4 Action entry (extended)

Order of keys: the seven v2 keys, then the extension keys.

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
| `method` | always `"POST"` |
| `path` | `/api/v1/actions/<node id>/<key>` |
| `enabled` | false only when the entity cannot be driven: `select`/`number` without a state -> `why.code: "entity_unavailable"`. `switch` and `button` are always enabled |
| `why` | null iff `enabled` |
| `body` | the request body shape: switch `{"value":"bool"}`, select `{"value":"string"}`, number `{"value":"number"}`, button `null` |
| `control` | `switch` / `button` / `select` / `number` |
| `value` | current entity state: bool (switch), string (select), number with `decimals` (number); `null` for button and for an entity without state |
| `options` | select: setup-time list of option strings; else `null` |
| `min`, `max`, `step` | number: from the number's traits, emitted with `decimals`, **always numbers, never `null`** (ESPHome number traits always carry them); every other control: `null`. The validator rejects `null` for a `number` and a non-null value for any other control (`wrong_type`) |
| `unit` | number: unit of measurement or `null`; else `null` |
| `result` | `null` until first invoked since boot; then the last result (5.5) |

The validator accepts an action without the extension keys (older producer). If present,
each extension key must have the type above; `control` outside the four known values is a
violation `unknown_control` for the validator and is rendered as unrecognised (disabled) by
the page.

Select option strings must fit in 63 UTF-8 bytes and contain no NUL. Known YAML options that
exceed this are rejected at config time; runtime-only oversized options disable that action,
with a warning, and are not advertised. An oversized dynamic state is unavailable. Oversized
request text is refused with result `value: null`, so no response echoes a split UTF-8 character.

### 5.5 Action result (R26–R28)

`result = {state, why, age_ms, value}`:

- `state` in {`running`, `accepted`, `refused`}.
- `why` is **always** an object (a reason for every outcome): `running` -> `queued`;
  `accepted` -> `applied`; `refused` -> one of `invalid_body`, `wrong_type`, `out_of_range`,
  `unknown_option`, `disabled`, `body_too_large`. `detail` may carry prose.
- `age_ms`: ms since this result was set.
- `value`: the requested value as parsed (`null` for a button or an unparseable body).

`accepted` means the portal dispatched the queued action on the main loop and no error is observable
to it: `loop()` took the call off its slot and made the entity call (`turn_on()`/`turn_off()`,
`press()` or `perform()`), if the entity pointer is set. Those calls return nothing, so it is not a
claim that the entity took the command: a call the entity itself rejects (for example a number value
that ESPHome's `NumberCall::perform()` refuses) is still `accepted`, and so is an action whose
entity pointer is null, where no call is made. Nor is it a claim about what the commanded device
did; the entity's own state shows in `value` of the action entry and in any bound values.

### 5.6 Validator contract (`script/portal_schema.py`)

The validator is the conformance gate for envelopes of `schema_version: 2`, from this producer
and from older v2 producers alike. It is not the page: the page ignores unknown keys (R32);
the validator does not.

- **Closed key sets.** Envelope, `served_by`, peer, node, value, series, action, action
  result, why, provenance, `ancestor_role` and `links` entries are closed: a key outside the
  required + optional set of §5 is a violation `unknown_key`. Optional keys are: envelope
  `links`, `path`, `ancestor_role`; node `role`, `roles_available`; value `level`; action
  `control`, `value`, `options`, `min`, `max`, `step`, `unit`, `result`. A missing optional key is
  never a violation; a missing required key is `missing_key`.
- **Older envelopes must pass.** An otherwise valid v2 envelope with no `links`, actions
  carrying only the seven v2 keys, `series.class: null`, non-empty `peers` (validated per
  v2 peer rules) and every v2 `state` (incl. `down`, `unreachable`, `incompatible` with
  their v2 rules) is valid. A rejecting test for each of these would be a contract bug.
- **Key order is not checked by the validator.** JSON object order carries no meaning, and
  another v2 producer may serialise in a different order. This producer's order (§5.1, §5.3,
  §5.4) is pinned by the byte-identical golden fixture (PS-M1-08), not by the validator.
- `series_legend`: exactly the four-entry object of §5.1 or `null`; anything else is a
  violation. It must be `null` iff the tree carries no non-null `series`.
- v1.5 rules (each only when the key/code is present, so older envelopes pass): `level` outside
  `ok`/`warn`/`bad`/`null` -> `unknown_level`; a non-null `level` on a value with
  `value: null` -> `level_without_reading`; a node `ok` with a value at `warn`/`bad` ->
  `node_ok_with_limit`; `why.code: "limit"` whose evidence lacks `value` (string), `level`
  (`warn`/`bad`), `reading` or `bound` (object), or names a value of the node whose `level`
  differs -> `limit_evidence_mismatch`; `not_requested` on a state other than `unknown`, or
  on a node with a value that has a reading -> `not_requested_inconsistent`; `switched_off`
  on a state other than `absent` -> `switched_off_inconsistent`.

---

## 6. HTTP surface

All routes are claimed by the portal's `canHandle()`; anything else falls through to other
handlers on `web_server_base` (e.g. `captive_portal`) or to the server's 404.

| route | method | login | responses |
|---|---|---|---|
| `/` | GET | never | 200 `text/html; charset=utf-8`, `Content-Encoding: gzip`, `Cache-Control: no-store`, `X-Content-Type-Options: nosniff`, CSP as before; 403 (origin, below) |
| `/api/v1/state` | GET | never | 200 chunked JSON (`Cache-Control: no-store`), 204, 400, 404, 503 per §6.1; 403 (origin, below) |
| `/api/v1/actions/<node>/<key>` | POST | required | §6.2; route not claimed when the build has no action |
| AP-only routes | GET | never | §6.3; 403 (origin, below) |

Every route the portal claims, GET or POST, first passes `web_server_base`'s origin policy (its
allowlist, `allow any`, or same-host): a request whose `Origin` header the policy rejects gets `403`
before the portal dispatches it, whatever `auth:` says. A request without an `Origin` header passes
(PTL-ACT-5).

No GET route ever answers 401, whatever `auth:` says. With `auth:` set, a POST without valid
credentials gets `401` with
`WWW-Authenticate: Digest realm="Login Required", qop="auth", nonce=..., opaque=...`, empty
body, and **no side effect** (the tree and `seq` do not change). A valid Digest response
(`curl --digest -u user:pass`) passes only if its echoed `uri` equals the complete request
`req->uri` (including any query), its nonce was issued by this portal and remains live, and its
8-digit hexadecimal `nc` is nonzero and strictly greater than the last successfully authenticated
count for that nonce. The portal stores eight nonces in a fixed array for five minutes from
issuance. A fresh challenge takes an empty or expired slot first, then the oldest never-used
challenge, and evicts the oldest nonce that has already granted an action only when all eight
slots hold one; unauthenticated requests therefore cannot evict a nonce in active use. Invalid
requests receive a fresh challenge and cannot change the tree or `seq`. When the refusal is an
unknown, expired or evicted nonce or a non-increasing `nc` and the digest itself verifies, the
challenge carries `, stale=TRUE` ([RFC 7616 §3.3](https://www.rfc-editor.org/rfc/rfc7616#section-3.3)),
so a browser retries with the new nonce instead of prompting again; after a reboot the first
action likewise retries silently. Each refusal of a request that carried an `Authorization`
header logs its reason at DEBUG (malformed header, URI mismatch, unknown/expired nonce, `nc` not
increasing, credentials); the header-less first leg of the handshake logs nothing. A reverse
proxy that rewrites the path or query breaks the URI binding and is unsupported.
A build without configured/compiled authentication refuses every action with 401.

`auth:` over plain HTTP is **not a guard against someone on the same network**. Digest
`qop="auth"` does not authenticate the body or encrypt traffic: an observer can race an unused
header with a changed value on the same route, or attack captured credentials offline. Use a
protected network; path binding and replay tracking do not provide transport security.

### 6.1 State transport rules

| rule | response |
|---|---|
| query exceeds the generated capacity (longest configured node ID plus `path=`, `&after=4294967295` and NUL) | 400 |
| non-empty query with neither `path` nor `after` | 400 |
| unparseable `after` (decimal uint32 only) | 400 |
| the main loop does not supply the requested sample within 100 ms | 503 |
| `path` naming no node (checked before `after`) | 404 |
| `after` equal to `seq` | 204 |

The body is streamed in frames of at most 4096 bytes (`httpd_resp_send_chunk`); the response
buffer never grows with the tree.

### 6.2 Actions

Decoded NUL bytes in JSON keys/strings (including ignored fields) or form values are refused as
`invalid_body`; a suffix following a NUL cannot alias a key or option. A `\u` surrogate pair
decodes to its 4-byte UTF-8 character; a lone or mismatched surrogate half is `invalid_body`
(it never decodes to a stand-in such as `?` that could alias an option). JSON literals are
exact (`true`, `false`, `null`), in ignored fields too: `TRUE` is `invalid_body`.

An unreadable or oversized Authorization header gets 401. After authentication, an unreadable
or oversized Content-Type gets 400. Each header value must fit in the 4096-byte HTTP chunk
buffer including its terminating NUL.

The portal accepts either request body format.

- `Content-Type: application/json`: `{"value": <bool|string|number>}`; for a button the body
  may be empty (whitespace only is allowed) or `{}`; any object key is `400 invalid_body`.
- `Content-Type: application/x-www-form-urlencoded`: `value=<text>`; switch accepts
  `true/false/on/off/1/0`, number a decimal, select the option text. A button accepts only a
  zero-length form body; any field, including an unrelated key, is `400 invalid_body`.

Body over 256 bytes -> refused `body_too_large`.

| situation | HTTP | recorded in tree | response body |
|---|---|---|---|
| request origin rejected by `web_server_base` policy (before auth or dispatch) | 403 | no | server error response |
| credentials missing/invalid, mismatched URI, unknown/expired nonce or reused `nc` | 401 | no | empty |
| unknown node or key | 404 | no | empty |
| sample unavailable within 100 ms or the portal's lock not obtained within 200 ms | 503 | no | empty |
| action disabled | 409 | `refused` / `disabled` | result JSON |
| previous invocation still `running` | 409 | no (the running result stays) | `{"error":"busy"}` |
| body not parseable / no `value` (non-button) / any key or nonempty form body (button) | 400 | `refused` / `invalid_body` | result JSON |
| value of the wrong JSON type | 400 | `refused` / `wrong_type` | result JSON |
| body too large | 400 | `refused` / `body_too_large` | result JSON |
| number outside [min, max] or non-finite | 422 | `refused` / `out_of_range` | result JSON |
| select value not an option | 422 | `refused` / `unknown_option` | result JSON |
| valid | 202 | `running` / `queued`, then `accepted` / `applied` on a later main-loop pass (see Execution) | result JSON |

The rows apply in this order: origin (403), then credentials (401), then the route (404), then the
sample and lock (503), then the evaluation checks in PTL-ACT-9's order (disabled, busy, size, syntax, type,
range or option; so an oversized body is `body_too_large` even when it does not parse). So with
`auth:` set, a POST without valid credentials to an unknown node or key gets `401`, not `404`; it
gets `404` only once its credentials pass.

Rejected by `web_server_idf` **before** the portal sees the request, so never recorded and
not the portal's to change: a POST without a `Content-Length` header -> `411` (for a button
send an empty body, e.g. `curl -X POST -d '' ...`); a form-encoded body over 1024 bytes
(`CONFIG_HTTPD_MAX_REQ_HDR_LEN`) -> `400`. Note that `curl -d` without `-H 'Content-Type:
application/json'` sends a form body, so `{"value":...}` sent that way is `invalid_body`;
use `-d 'value=true'` or set the JSON content type.

Result JSON: `{"seq": <seq after recording>, "node": "<id>", "key": "<key>", "result": {...}}`,
`Content-Type: application/json`.

Execution: a state request or an authenticated POST to a known action requests a fresh sample.
The serialized httpd task advances a request generation, wakes the main loop and waits up to
100 ms for that generation. The main loop samples values, absence, links, action availability,
limits, pending slots and results before dispatching actions already pending in that sample.
A pass with action work alone skips sampling. The loop disables itself once there is no work left.

The httpd task evaluates and renders from the frozen sample. A request whose sample captures a
pending action can still see `running` / `queued` or return `409 busy` while that pass applies
the action. The next sample shows `accepted` / `applied`. If the sampled action is disabled,
the POST returns `refused` / `disabled` ahead of the busy check and leaves the queued command
intact. If completion won the race, the live result retains that completion.

The action mutex guards the live result and each pending slot. `loop()` takes pending commands
with a zero-wait mutex check and leaves them for a later pass on contention. It invokes
`turn_on()/turn_off()`, `press()`, `make_call().set_option().perform()`, or
`make_call().set_value().perform()` outside the mutex and then records completion under it.
**No entity method is called on the httpd task.** Each accepted command is dispatched once.

Shutdown: `web_server_base` keeps serving until the restart, so the portal must not destroy
anything the httpd task uses (mutex, sample semaphore, buffers) in `on_shutdown()`/`teardown()`. A request that
arrives during shutdown is served or refused normally, never a crash.

### 6.3 AP fallback and captive detection

While `captive_portal` is active (`captive_portal::global_captive_portal->is_active()`, only
compiled with `USE_CAPTIVE_PORTAL`):

- The portal owns `/`, `/api/v1/state` and the actions route as always.
- The captive portal's own routes stay with it: `/config.json`, `/wifisave`, and the WiFi setup
  page at the fixed path **`/wifi`** (the portal never claims these three).
- Every other GET is claimed by the portal and answered `302 Found` with
  `Location: http://<soft-AP IP>/` (e.g. `/generate_204`, `/hotspot-detect.html`,
  `/connecttest.txt`, `/ncsi.txt`). A phone's captive detection therefore opens the portal.
- The envelope carries `links` (§5.1) with
  `{"rel":"wifi_setup","label":"WiFi setup","href":"/wifi"}`; the page shows it as a link in
  the header.

While the AP is not active, the portal claims only its three routes and `links` is `[]`.

---

## 7. Page (`index.html`)

- One file, no external resource, no build step; built-in asset <= 64 KiB gzipped (as
  embedded: `gzip -9`, mtime 0).
- No board name, address, MAC, vehicle name or private marker in the file.
- `KINDS` includes the neutral nouns `vehicle`, `component`, `bus`, `device`, `ecu`,
  `charger`, `battery`, `logger`, `gateway`, `network`, `sensor`, `actuator`, `module` in
  addition to the existing ones; an unknown kind renders generically and is named.
- Board hue table is keyed by nothing board-specific; a board without a known hue gets a hue
  derived from its name or the neutral dot.
- Actions render per `control`: switch -> toggle, button -> button, select -> dropdown,
  number -> number input + set button (min/max/step), plus a result chip (state, why code or
  detail, age). Disabled actions stay visible with their reason. Unknown `control` -> shown
  disabled as unrecognised. Requests use `fetch` with JSON bodies; a 401 on a POST lets the
  browser's own Digest prompt handle the login. The page itself never needs a login.
- Repaint: a toggle or a button never holds the repaint. Only a number input or a dropdown
  the user touched within the last 10 s holds the node card; header, banners, crumbs and peers
  repaint regardless, a dropdown change blurs it, and navigation always repaints (bench
  2026-10-12: a focused toggle or dropdown froze the whole page, result chip included).
- Clocks: while the envelope is held (204), the page advances `served_by.uptime_ms` and
  `result.age_ms` by the time since the envelope arrived (neither is in the fingerprint and
  both only grow). Provenance ages are not advanced (a value re-published unchanged gets
  younger without a new `seq`); instead the page fetches the full envelope without `after` at
  least every 5 s.
- Each entry of the envelope's `links` is shown as a link in the header (the WiFi setup link
  while the AP is active).
- Kind views (an extra or replacing section for one `kind`, e.g. the inherited `pack`, `cse`,
  `ti`, `dtc`, `dtcs`, `wake_holds`, `capture`, `census` views) are allowed as catalogue
  entries: they are keyed by `kind` only, fall back to the generic card when their data is not
  there, and contain no vehicle, board or bench identity. A kind no view knows renders
  generically.

---

## 8. M2 decision: `web_server_base` handler, not an own httpd

**Decided: the portal is an `AsyncWebHandler` on `web_server_base`.** Investigation against
the pinned ESPHome 2026.7.0 (`esphome/components/web_server_idf/web_server_idf.{h,cpp}`,
`web_server_base/web_server_base.{h,cpp}`, `captive_portal/captive_portal.{h,cpp}`):

1. `AsyncWebServer::request_handler_()` calls the first handler whose `canHandle()` is true and
   runs `handleRequest()` synchronously on the httpd task.
2. `AsyncWebServerRequest` has `operator httpd_req_t *()`. Inside `handleRequest()` the portal
   can call `httpd_resp_set_status/type/hdr` and `httpd_resp_send_chunk` exactly as the
   previous own-httpd code did. Streaming is therefore available unchanged; the
   `AsyncResponseStream` (which buffers into a `std::string`) is **not** used.
3. POST bodies: `application/json` arrives via `handleBody()` in chunks of <= 1460 bytes,
   then `handleRequest()`; form bodies arrive pre-parsed (`arg("value")`).
4. Auth: `AsyncWebServerRequest::authenticate()` / `requestAuthentication()` exist when
   `USE_WEBSERVER_AUTH` (+ `_DIGEST`) is defined; the portal emits those defines itself. The
   portal registers an origin-only wrapper with `add_handler_without_auth()` and checks credentials itself, on the
   POST route only, so GET can never be locked and the portal's credentials are not shared
   with other handlers. This deviates from "set the base credentials" in the original plan on
   purpose.
   The wrapper uses `GuardMiddlewareHandler::check_origin_()` from pinned ESPHome 2026.11:
   it applies the shared allowed-origins table and allow-any define without duplicating
   `is_origin_allowed()`. Rejected requests are logged and answered 403 before dispatch;
   their streamed body chunks never reach the portal's buffers. This applies to all methods,
   including form and text/plain POSTs, regardless of portal authentication. As upstream,
   requests without Origin and same-origin requests are allowed by default.
5. Handler order: the portal registers in `setup()` (priority `WIFI - 1`, like `web_server`),
   `captive_portal` only when the AP starts, so the portal is asked first. While the AP is
   up the portal also claims every GET except `/wifi`, `/config.json` and `/wifisave` (§6.3);
   `captive_portal`, whose `canHandle()` accepts any GET while active, gets exactly those
   three and serves its WiFi page at `/wifi`.
6. The raw path skips `init_response_()`, so the base's default
   `Access-Control-Allow-Origin: *` header is not sent: same-origin, as before.

Series element providers still run on the httpd task during rendering. The generation handoff
freezes sampled values, absence verdicts, links and actions. Series readings are evaluated on demand.

**Risk: httpd task stack.** `web_server_idf` starts httpd with the IDF default stack
(4096) + 256 = 4352 bytes; the previous own httpd used 6144. Mitigation required: no buffer
>= 256 bytes on the stack in the request path (the 4096-byte chunk buffer and the per-series
element buffer are members), and the bench measures the httpd task's stack high-water mark
after serving the largest test tree (PS-M2-07).

**Fallback trigger (D4):** the default stays `web_server_base`. Only if PS-M2-06 or PS-M2-07
fails on the bench and cannot be fixed inside the handler does the spec owner decide, from the
measured numbers, on an own httpd (stack 6144, own Digest check) and record the decision and
its heap cost here.

**Numbers** (filled in by M4/M5; tester reports, spec owner records):

| build (same fictional tree) | static RAM (compile) | free heap idle | max block idle |
|---|---|---|---|
| portal + captive_portal | tbd | tbd | tbd |
| previous component + `web_server` v3 on :81 + captive_portal | tbd | tbd | tbd |

---

Codegen emits the node, series, value and action definitions as static constant tables. Entity
bindings and provider source slots are initialized in RAM before component setup. Values use
a separate array of readings for the request snapshot. The portal borrows a select's flash-backed
option table and retains the setup-time entries for a runtime-owned table, since the select
can replace that table while serving requests.

## 9. Acceptance criteria

Tier legend: **py** pytest (schema/codegen/asset/tool), **host** `make -C tests/host`,
**cfg** `esphome config`, **cc** `esphome compile`, **bench** a bench board per
`tests/hil/HIL.md`, **rev** code review by the spec owner.

### Global

| ID | criterion | tier |
|---|---|---|
| PS-G-01 | `script/check.sh` exits 0 (private-data guard, pytest, host, clang-format, `script/test_build_components.py config` over every test/validate fixture) | all |
| PS-G-02 | No existing component's files change; nothing private (vehicle names, real MACs/IPs, captures, sibling-repo paths) in any tracked file, commit message or PR text | py, rev |
| PS-G-03 | Every `tests/components/portal/test*.yaml` is in the CI compile matrix | rev |

### M0 — spec

| ID | criterion | tier |
|---|---|---|
| PS-M0-01 | This file exists, is neutral, and passes `check_no_private_data.py` | py |

### M1 — move, generic

| ID | criterion | tier |
|---|---|---|
| PS-M1-01 | `components/portal/{__init__.py,portal.h,portal.cpp,portal_core.h,index.html}` exist; `portal_core.h` includes only `<cstddef>`, `<cstdint>`, `<cstring>` and compiles in the host build | host, py (include grep) |
| PS-M1-02 | Every schema rule of §4.1, 4.3–4.5 has an accepting and a rejecting pytest case (segment/key patterns, duplicates, exclusivity, evidence-gated codes, budget derivation incl. all null spellings, binary_sensor cadence/budget, series frame/provider rules, role rules, unknown_when/trust_from targets, text_max range, port 32767/65535) | py |
| PS-M1-03 | `owns` rules of §4.2: unknown id, duplicate, identity-without-owns rejected; a config that compiles `uds`/`isotp` but declares `owns: []` without identity is valid; `resolved` owns equal YAML | py |
| PS-M1-04 | Provider registry: only `switch_off` by default (v1.5); unknown provider rejected with the (empty) list; a provider registered by the test validates, missing/extra args rejected, codegen emits one deduplicated thunk per (provider, args) whose text has each `{arg}` replaced by the validated value, `{{`/`}}` as literal braces, and the §4.6 names in scope | py |
| PS-M1-05 | Root node: id `car`, kind `car`, label `root_label` (default `Vehicle`) | py (codegen), host |
| PS-M1-06 | `submodule_position`/`submodule_size` rules of §4.5 incl. the derived `resolved_pack_index_base` | py |
| PS-M1-07 | Envelope emitter: all ported core cases pass (ChunkWriter framing at 4096, JSON escaping, number formatting, `parse_after`, `has_node`, resolve/derivation table, child propagation, skeleton provenance, `path`/`ancestor_role` order and cycle guard, series pairing/clamp/legend, absent_fn single evaluation, fingerprint ignores age but not state, flush failure propagates) under ASan/UBSan | host |
| PS-M1-08 | Wire compatibility: fictional golden fixtures in `tests/portal/fixtures/` validate with `portal_schema`; at least one fixture is byte-identical to the core's output for the same snapshot (host or py-driven) | host, py |
| PS-M1-09 | `script/portal_schema.py`: every rule of §5 has a rejecting case with its violation code; the §5.6 compatibility list has an accepting case each (no `links`, 7-key actions, `class: null`, a non-empty `peers`, a reordered envelope); CLI exit codes 0/1; never raises on non-dict / missing keys | py |
| PS-M1-10 | `web_asset:` replaces the embedded bytes (codegen embeds the gzip of the given file); missing file rejected | py |
| PS-M1-11 | Built-in `index.html`: <= 64 KiB gzipped, no `http://`/`https://` resource reference, no private marker, `KINDS` contains the §7 neutral nouns | py |
| PS-M1-12 | `tests/components/portal/test-minimal.esp32-c6-idf.yaml` (no actions, no auth) passes cfg and cc | cfg, cc |

### M2 — on `web_server_base`

| ID | criterion | tier |
|---|---|---|
| PS-M2-01 | No `httpd_start` in `components/portal/`; the portal registers via `web_server_base` (`init()` + `add_handler_without_auth`) | py (grep), rev |
| PS-M2-02 | `portal` + `web_server` in one config is rejected with the §4.8 message | py |
| PS-M2-03 | `port:` reaches `web_server_base::set_port`; with `captive_portal` + `wifi: ap:` the config compiles | py (codegen) or cc |
| PS-M2-04 | `auth:` emits `USE_WEBSERVER_AUTH` and `USE_WEBSERVER_AUTH_DIGEST`, no `auth:` emits neither; actions without `auth:` are rejected with a migration error; `auth:` with empty username or password rejected; `protect:` is rejected as an unknown key | py |
| PS-M2-05 | `canHandle()` claims exactly the three routes of §6 (POST route only when actions exist) while the AP is inactive, and additionally every GET except `/wifi`, `/config.json`, `/wifisave` while it is active | host (if the route matcher is in the core) or rev |
| PS-M2-06 | On a board: `GET /api/v1/state` with the full test tree (> 4096 bytes) arrives with `Transfer-Encoding: chunked`, complete, and passes `script/portal_schema.py` | bench |
| PS-M2-07 | On a board: httpd task stack high-water mark after serving the full state is >= 1024 bytes (logged at VERBOSE by the portal) | bench |
| PS-M2-08 | On a board: the §6.1 table (400 / 404 / 204 / 503-not-required) holds | bench; host for parsing |
| PS-M2-09 | On a board with `auth:`: `GET /` and `GET /api/v1/state` without credentials 200; POST without credentials 401 with a Digest challenge and `seq` unchanged; POST with `curl --digest` 202. A config with actions without `auth:` is rejected; a no-action image keeps GET public and has no POST route | bench |
| PS-M2-10 | AP fallback (STA not reachable, AP up): `curl http://192.168.4.1/` returns the portal page; `/api/v1/state` validates and carries the `wifi_setup` link; `/wifi` returns the captive portal's WiFi page; `/config.json` returns its JSON | bench |
| PS-M2-12 | Captive detection lands on the portal: with the AP up, `GET /generate_204`, `/hotspot-detect.html`, `/connecttest.txt` and an arbitrary path answer `302` with `Location: http://192.168.4.1/`; a phone joining the AP opens the portal page in its captive sheet; with the AP down those paths are not claimed and `links` is `[]` | bench (phone check optional, curl mandatory) |
| PS-M2-13 | `links` emission: empty list without AP; the `wifi_setup` entry with AP; shape validated by `portal_schema` (rejecting cases for missing/empty fields and `href` without leading `/`); a change advances `seq` | host, py |
| PS-M2-11 | §8 numbers table filled: static RAM of both builds, free heap and max block idle before/after on the bench board | cc, bench |

### M3 — actions

| ID | criterion | tier |
|---|---|---|
| PS-M3-01 | §4.7 schema: each control type accepted; zero or two entity keys, duplicate key, `decimals` on non-number, bad key pattern rejected | py |
| PS-M3-02 | A node without actions emits `"actions":[]`; a build without any action claims no POST route | host/py, bench |
| PS-M3-03 | Action entry emission for each control (enabled, disabled with `entity_unavailable`, value null without state, options, min/max/step/unit) matches §5.4 key order and types, and validates | host, py |
| PS-M3-04 | Request parsing per §6.2 (JSON and form, each control, type errors, range, options, size) yields the right outcome code; refusals record `refused` with the right `why.code`; busy is not recorded | host |
| PS-M3-05 | Fingerprint/seq advances on action value, enabled or result change and not on `result.age_ms` alone; `?after=<old seq>` returns a body after a POST | host, bench |
| PS-M3-06 | On a board: switch round-trip — POST `{"value":true}` -> 202 `running`; a following state shows `accepted`/`applied` and `value: true`; POST false reverts; same for one select or number | bench |
| PS-M3-07 | On a board: unknown node/key 404 (with `auth:`, sent with valid credentials; without them it is 401, §6.2 order); with `auth:` a POST without credentials 401 and `seq` unchanged; out-of-range 422 recorded as refused | bench |
| PS-M3-08 | Page renders toggle, button, dropdown, number input, the result chip and the envelope's `links`; sends JSON via `fetch`; never requests credentials for GET (static checks; optional `node` smoke test skips without node) | py |
| PS-M3-09 | No entity control call on the httpd task; pending slots and results guarded by the mutex | rev |
| PS-M3-10 | Page repaint hold and local clocks per §7 (core `holdsRepaint`/`advanceClocks` under node; on a board a toggle shows its result chip without moving the focus, uptime and chip ages keep counting) | py, bench |

### M4 — docs and example

| ID | criterion | tier |
|---|---|---|
| PS-M4-01 | `tests/components/portal/test.esp32-c6-idf.yaml`: fictional vehicle (bus, device, logger nodes), values of all three entity kinds, a series, all four action kinds (template entities, nothing on a vehicle bus), `auth:`, `wifi: ap:` + `captive_portal`; cfg + cc green | cfg, cc |
| PS-M4-02 | `tests/components/portal/test-asset.esp32-c6-idf.yaml` with `web_asset:` passes cfg + cc | cfg, cc |
| PS-M4-03 | `docs/portal-user-guide.md`, README component list, a `portal` + `bench-pending` issue for open bench items exist | rev |

### M5 — bench

| ID | criterion | tier |
|---|---|---|
| PS-M5-01 | One bench board identified by MAC, flashed with the M4 test config; its previous image restored afterwards (same build string as before) | bench |
| PS-M5-02 | PS-M2-06..10 and PS-M3-06..07 run on that board, results in the PR | bench |

### M6 — Daumen (v1.5)

| ID | criterion | tier |
|---|---|---|
| PS-M6-01 | §4.3 limits: `warn`/`bad` (below/above, at least one) on sensor values, `warn_when`/`bad_when` on binary values accepted; on the wrong kind or on text rejected; `expert` accepted | py |
| PS-M6-02 | §4.7/4.9 `confirm: hold`, `group`, `before` (select/number/switch ref, typed value, select options and number range where known) accepted; unknown ref, non-control ref, wrong type, unknown option rejected | py |
| PS-M6-03 | §4.9 `lang`, `layout.tabs` (0..5, glance 0..4, node ids) and node `borrow` accepted; bad counts and unknown refs rejected with the valid list | py |
| PS-M6-04 | §4.9 injection: the token in the page is replaced by the hints JSON (built-in and `web_asset:`), a page without the token is embedded unchanged, `<` is escaped | py |
| PS-M6-05 | §5.3 `level` derivation (below/above strictness, bad over warn, bool, no reading -> null) and node `limit` with evidence, worst-wins, first-in-order tie | host |
| PS-M6-06 | §5.3 precedence table, incl. `not_requested` (no parent upgrade, not in parent evidence, normal after first reading) | host |
| PS-M6-07 | §4.6 `switch_off`: absent while off with `switched_off` and the action evidence, `{}` without an action, values still emitted, seq advances on a switch change | host, py |
| PS-M6-08 | §5.6 v1.5 validator rules: each has a rejecting case; envelopes without `level` still pass | py |
| PS-M6-09 | `tests/components/portal/test.esp32-c6-idf.yaml` carries every v1.5 key; cfg + cc green; static RAM before/after recorded in the PR | cfg, cc |

---

## 10. Open decisions

All four were decided by the owner on 2026-10-12.

| # | question | decision |
|---|---|---|
| D1 | Busy POST (409) is not recorded in the tree | accepted: the running result stays visible |
| D2 | Does viewing need a login? | no: `/` and `/api/v1/state` never need one; `auth:` is required with actions and guards only the POST route; `protect:` removed. Digest over plain HTTP is not a guard against someone on the same network (revised for #188, 2026-12-08) |
| D3 | Who owns `/` while the AP is up? | the portal; the WiFi setup page stays at `/wifi`, the portal links to it, and captive detection is redirected to the portal (§6.3) |
| D4 | Own httpd? | default stays `web_server_base`; the spec owner decides from bench numbers (§8) |

---

## 11. Change process

Spec changes are made by the spec owner, noted on the team board, and committed with the
acceptance IDs they touch. The implementer and tester do not edit this file.

---

## 12. Requirements and traceability (v1)

### 12.1 Status, scope, form

- **Status:** v1 baseline recorded the code at `dedae38`. The #187 and #188 fixes revise
  PTL-ACT-1, PTL-ACT-6, PTL-ACT-9 and PTL-V-5, their acceptance and traceability below;
  those source references follow HEAD. Other code references in this section remain pinned
  to the baseline. D5–D9 were closed by PR #216 (#189); D10, D13 and D14 are removed after
  implementation here, with hardware verification still pending in #187/#188.
- **Scope:** every path by which the portal can cause a write or a bus transmission (§4.7, §6.2,
  origin guard, handler rules) first, then §4.8, §5 with §5.6, §6.1, §6.3 and the §9 acceptance
  criteria. §4.1–§4.6 and §4.9 appear only through their §9 rows; §7 only where the page itself
  sends POSTs.
- **Owner and change process:** the spec owner of §2; changes per §11 and
  [PLAN-robustness.md §The loop](PLAN-robustness.md#the-loop-per-work-package). A PR that changes
  cited code updates the cite and the §12.8 row in the same PR.
- **Form:** each requirement is `**PTL-<AREA>-<n>**` and one normative *shall* sentence, then
  *Acceptance* and *Source*. `file:line` is relative to `components/` unless it names another root
  (the [ARCHITECTURE.md](ARCHITECTURE.md) convention). The §9 criteria keep their M-label:
  `PTL-M3-04` is `PS-M3-04`, and the §9 row text is its normative sentence and acceptance (§12.7).
- **Contexts:** the httpd task of `web_server_base` (IDF default priority, not set by us) runs
  `canHandle`, `handleBody`, `handleRequest`. The ESPHome main loop services a requested sample
  before dispatching pending actions (§6.2, `Portal::loop()`;
  [ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts)).

### 12.2 Actuation (PTL-ACT)

The portal registers no ESPHome automation action, condition or trigger. It transmits nothing
itself. It reaches a bus only by driving an entity bound in YAML, and then only through that
entity's own code and automations, with exactly the gates of the
[TX gate matrix](ARCHITECTURE.md#tx-gate-matrix) rows those reach
([§Indirect TX paths](ARCHITECTURE.md#indirect-tx-paths)). Bound to the gateway switch, a POST
re-enables or disables every new CAN TX admission (rows (c)–(l)).

| Path | Entity call | Trigger | Device-side gates |
|---|---|---|---|
| switch action | `turn_on()` / `turn_off()` | POST with a bool | origin policy, required Digest `auth:` with URI/nonce/count checks, validation, one pending slot |
| button action | `press()` | POST, empty body or empty JSON object | same |
| select action | `make_call().set_option(text).perform()` | POST with an option string | same, with the setup-time option list |
| number action | `make_call().set_value(x).perform()` | POST with a finite number | same, plus the sampled `min`/`max` |
| page `before[]` | the four rows above, in order | the page, before a main action | each is an ordinary POST with the same gates |

**PTL-ACT-1** The portal shall drive an entity only through an action declared in YAML on a node and
bound to exactly one `switch`, `button`, `select` or `number` of the matching domain, and shall claim
the POST route `/api/v1/actions/<node>/<key>` only when the build declares at least one action.
*Acceptance:* zero or two entity keys, an ID of the wrong domain and a missing ID are config errors;
with no action declared, `match_route` returns `NONE` for every POST and `PORTAL_MAX_ACTIONS` is the
floor 1. Actions without `auth:` are config errors; an unauthenticated build fails closed.
*Source (HEAD):* `portal/__init__.py:617-650`, `:1110-1129`, `:1364-1382`, `:1597-1615`;
`portal/portal_core.h:2340-2369`; `portal/portal.cpp:517-521`, `:685-710`.
*Rationale:* nothing is controllable by default (G5); a build with no `actions:` has no write path.

**PTL-ACT-2** `perform_action_` shall be the only code that calls an entity, and it shall make exactly
the one call of the table above for the action's control with the parsed value: `turn_on()` for
`true`, `turn_off()` for `false`, `press()`, `set_option(text)`, `set_value(number)`.
*Acceptance:* a switch POST `{"value":true}` followed by one `loop()` leaves the bound switch on; no
other entity method is called from `components/portal/`.
*Source:* `portal/portal.cpp:419-453`.

**PTL-ACT-3** No entity method shall run on the httpd task: `serve_action_` shall only validate,
record and fill the action's one pending slot under `mutex_`, and `run_actions_()` shall take
each pending value, call `perform_action_` outside the mutex and then record
`accepted`/`applied`.
*Acceptance:* after a 202 the bound entity is unchanged until the next `loop()`; after it, the state
shows `accepted`/`applied`.
*Source:* `Portal::loop()`, `Portal::run_actions_()`, `Portal::serve_action_()`.
*Rationale:* entity code (and any automation that transmits) runs where every other ESPHome action
runs; the TX gates of the reached rows are loop-only.

**PTL-ACT-4** Each accepted POST shall cause exactly one entity call: while an action's slot is
pending and the action stays enabled, a further POST to it shall answer `409 {"error":"busy"}`
without touching the slot or the recorded `running` result, and `run_actions_` shall clear the slot under the mutex after the call
(waiting without timeout for the record, so the call is never repeated). `run_actions_` uses a
zero-wait mutex try and leaves the remaining actions to a later pass on contention, so a queued call
can slip one or more passes (§6.2 Execution).
*Acceptance:* if the second POST samples the pending command, the responses are 202 then 409
and the first command calls the entity once.
*Source:* `Portal::run_actions_()`, `Portal::serve_action_()`, `core::evaluate_action_json()`,
`core::evaluate_action_text()`.

**PTL-ACT-5** Every request the portal claims, GET or POST, shall pass `web_server_base`'s origin
policy (its allowlist, `allow any`, or same-host) before dispatch: a rejected origin gets `403`, a
WARN `no action dispatched`, and its body chunks never reach `handleBody`.
*Acceptance:* under each of the three policies a foreign `Origin` yields 403 with no dispatch and no
buffered body; no `Origin` or an allowed one is dispatched.
*Source:* `portal/portal.cpp:17-35`, `:217-218`; esphome `components/web_server_base/web_server_base.cpp:78-87`.

**PTL-ACT-6** The action route shall require a Digest response accepted by `web_server_idf`
whose echoed `uri` equals `req->uri`, with `qop=auth`, a portal-issued unexpired nonce and a
strictly increasing nonzero 8-hex-digit `nc`, before anything else in `serve_action_`.
Duplicate security fields and malformed headers are refused. Only successful credential
verification advances `nc`. Eight fixed slots expire five minutes after issuance; a new
challenge replaces an empty or expired slot, else the oldest never-used one, else the oldest in
use; the 64-bit clock prevents expiry from reviving at 32-bit uptime wrap. Failure gets `401` with a fresh
`WWW-Authenticate: Digest realm="Login Required", qop="auth", nonce, opaque`, an empty body,
no record, no `seq` change and no slot, also for an unknown node/key. Without configured or
compiled auth, actions fail closed with 401. GET routes never check credentials. A refused
nonce or count whose digest verifies appends `, stale=TRUE` to the challenge (RFC 7616 §3.3);
a malformed header or mismatched URI never reaches the hash check and is never stale. Every
refusal with an `Authorization` header logs its reason at DEBUG.
*Acceptance:* missing credentials, mismatched URI, unknown/expired/evicted nonce or reused
nonce/count → 401 with `seq` unchanged; valid credentials and increasing count → 202; a valid
digest on an expired/unknown nonce or reused count → challenge with `stale=TRUE`, invalid
credentials → without it; unauthenticated challenges do not evict a nonce in use; a header `uri`
without the request's query string → 401.
*Source (HEAD):* `portal/portal.cpp:608-692` (`parse_digest_fields`), `:700-737` (`authorized_`),
`:740-766` (`find_live_nonce_`, `nonce_slot_for_challenge_`), `:769-805` (`send_unauthorized_`);
`portal/portal.h:203-217` (`nonces_`); esphome 2026.11.0
`components/web_server_idf/web_server_idf.cpp` `check_digest_auth` (unchanged).
*Rationale:* viewing stays open (§10 D2); plain HTTP Digest does not protect against a peer
on the same network, including a race using an unused header with a modified body (§6).

**PTL-ACT-7** A POST whose `<node>/<key>` names no declared action shall get `404` with an empty
body and no record, with `auth:` only once its credentials pass (PTL-ACT-6, §6.2 order); a path
with a `/` inside the node part or an empty part shall not be claimed.
*Acceptance:* `/api/v1/actions/nope/x` and `/api/v1/actions/<node>/nope` → 404, tree unchanged;
`/api/v1/actions/dev/key/extra`, `/api/v1/actions//key`, `/api/v1/actions/dev/` are not claimed.
*Source:* `portal/portal.cpp:725-745`; `portal/portal_core.h:2343-2360`.

**PTL-ACT-8** If a fresh sample is unavailable within 100 ms or the portal's mutex is not obtained
within 200 ms, a POST shall get `503` with an empty body and nothing recorded.
*Acceptance:* with the sampler stalled or the action mutex held after sampling, POST → 503,
no slot, no result, `seq` unchanged. Every `503` the portal answers to a POST records nothing, so the
built-in page sends that POST again, at most three times, 100 ms apart; no other status is retried.
*Source:* `Portal::request_snapshot_()`, `Portal::serve_action_()`, `portal/index.html` `fetchRetry()`.

**PTL-ACT-9** Request evaluation shall check, in this order: disabled (`409`, recorded
`refused`/`disabled`), busy (PTL-ACT-4), body length over 256 bytes (`400 body_too_large`), a decoded
NUL in a form value (`400 invalid_body`), unparseable JSON, a JSON NUL or a missing `value` on a
non-button (`400 invalid_body`), wrong type (`400 wrong_type`), non-finite or outside the sampled
`[min, max]` (`422 out_of_range`), not an option or longer than 63 bytes (`422 unknown_option`);
otherwise `202`, recorded `running`/`queued`. A button shall accept only an empty body
(whitespace allowed for JSON), an empty JSON object, or a zero-length form body; any JSON key
or nonempty form body is `400 invalid_body`. Form switch values are `true/false/on/off`
(case-insensitive) and `1/0`.
*Acceptance:* each row of the §6.2 table yields its HTTP code and `why.code`; exactly 256 bytes is
accepted, 257 is `body_too_large`; evaluation changes no sample.
*Source (HEAD):* `portal/portal_core.h:2031-2118`, `:2199-2307`; `portal/portal.cpp:832-884`.

**PTL-ACT-10** A value containing a decoded NUL (JSON key or string, including ignored fields, or a
form value) shall be refused `invalid_body`, and an over-long text shall be refused with result
`value: null`, so no suffix can alias a key or option and no response echoes a split UTF-8 character.
*Acceptance:* `"run\0suffix"` for option `run` → 400 `invalid_body`; a 62-byte + `é` select value →
refused with `value` kind `NONE`.
*Source:* `portal/portal_core.h:2102-2107`, `:2125-2126`, `:2226-2227`, `:2267-2300`.

**PTL-ACT-11** A `select`/`number` action shall be disabled (`enabled: false`, `entity_unavailable`,
POST → 409 `disabled`) while its entity has no state; a select whose options at setup contain one
of 64 bytes or more shall be disabled for the whole run with a WARN and `status_set_warning`, and a
select state that does not fit shall make the action unavailable. Switch and button actions are
always enabled.
*Acceptance:* a select with an oversized option advertises no options and refuses POSTs; a number
with `NaN` state is disabled.
*Source:* `portal/portal.cpp:193-216`, `:241-296`; `portal/portal_core.h:2132-2134`.

**PTL-ACT-12** Every evaluated POST except busy (PTL-ACT-4) shall be recorded in the action's result
(state, code, parsed value, time) under the mutex, advance `seq` per the fingerprint, and be
answered with `{"seq","node","key","result"}` (`age_ms` 0, `Cache-Control: no-store`); 401, 404 and
503 (PTL-ACT-6, -7, -8) are not evaluated and record nothing; `run_actions_` shall record
`accepted`/`applied` after the entity call whether or not the entity acted on it.
*Acceptance:* the response reports `age_ms` 0. While the sample still shows the recorded result
and the fingerprint is unchanged, the state response has the same `seq` and reports the result's
age since it was recorded. After dispatch, the next sample shows `accepted`/`applied`.
*Source:* `Portal::run_actions_()`, `Portal::request_snapshot_()`, `Portal::serve_action_()`,
`core::detail::write_action_response()`.

**PTL-ACT-13** `confirm`, `group` and `before` shall reach only the page's injected hints JSON; the
firmware's action table shall receive key, label, entity and `decimals` only, so a client that
ignores the hints gets the plain action.
*Acceptance:* the generated `add_action_*` calls are identical with and without the hints.
*Source:* `portal/__init__.py:1201-1268`, `:1566-1582`.

**PTL-ACT-14** A `before[]` entry shall be a `<node>/<key>` reference to a select, number or switch
action other than the action itself, with a value of that control's type that, where the target
entity's config is known, is one of the select's `options` or inside the number's
`[min_value, max_value]`; anything else is a config error naming the reference.
*Acceptance:* unknown ref, self ref, button ref, wrong type, unknown option and out-of-range value
are rejected; the error for an unknown ref lists the valid ones.
*Source:* `portal/__init__.py:970-996`, `:1040-1080`.

**PTL-ACT-15** The built-in page shall send a `before[]` sequence one POST at a time in order, start
the next only after the previous one's result reads `accepted`, and abort the sequence, without the
main POST, on a refusal, a missing result, an HTTP/network/JSON failure or 4 s without completion; a
response arriving after the abort shall not resume it.
*Acceptance:* each failure scenario (`network`, `http`, `json`, `hung`, `late`, `missing`, `refused`, `unexpected`, `timeout`) sends only the first POST and
show the prerequisite error next to the control; the success scenario sends first, second, main.
*Source:* `portal/index.html:559-623`.

**PTL-ACT-16** Shutdown and teardown shall destroy nothing the httpd task uses (mutex, sample
semaphore, buffers), and
the streamed POST body shall belong to the request that streamed it: restarted at index 0 or for a
new request, cleared after every handled request, and read only when the request address matches
and both the streamed total and stored byte count equal the current Content-Length.
Oversized bodies still return `body_too_large` without parsing.
*Acceptance:* the portal has no `on_shutdown`/`teardown`/destructor that deletes or frees, no
`vSemaphoreDelete`; a body from request N is never evaluated for N+1.
*Source:* `portal/portal.cpp:543-553`, `:576-578`, `:770-771`; `portal/portal.h:252-256`.

### 12.3 Component-level validation (PTL-V)

**PTL-V-1** The component shall validate only on ESP32 with ESP-IDF.
*Acceptance:* ESP8266 and ESP32-Arduino configs are rejected.
*Source:* `portal/__init__.py:1150-1151`.

**PTL-V-2** The component shall depend on `network`, auto-load `web_server_base`, and reject a
config that also has `web_server:` with the §4.8 message.
*Source:* `portal/__init__.py:54-56`, `:1157-1165`.
*Acceptance:* `portal` + `web_server` → error naming both; `web_server` is never loaded.

**PTL-V-3** `port` shall default to 80, reach `web_server_base::set_port`, and reject 32767 and
65535. *Acceptance:* both ports rejected, others accepted, `set_port(<port>)` in the generated code.
*Source:* `portal/__init__.py:346-350`, `:1130`, `:1365-1367`.

**PTL-V-4** `web_asset:` shall resolve relative to the YAML and a missing file shall be an error
naming the path. *Acceptance:* missing file rejected with its path; an existing relative path accepted.
*Source:* `portal/__init__.py:820-832`.

**PTL-V-5** `auth:` shall be required whenever any node declares actions, require a non-empty `username` and
`password`, allow no other key (`protect:` does not exist), and emit `USE_WEBSERVER_AUTH` and
`USE_WEBSERVER_AUTH_DIGEST` only when present.
*Acceptance:* actions without auth rejected with instructions to add username/password or remove
actions; a read-only config needs no auth; empty or missing credential rejected; defines present iff `auth:`.
*Source (HEAD):* `portal/__init__.py:826-831`, `:1119-1124`, `:1384-1387`.

**PTL-V-6** The component shall consume 3 sockets (`socket.consume_sockets(3, "portal")`); the
listening socket is `web_server_base`'s. *Acceptance:* a validated config registers 3 sockets for
`portal`. *Source:* `portal/__init__.py:1116-1119`, `:1153`.

**PTL-V-7** Codegen shall emit `USE_PORTAL`, `PORTAL_MAX_NODES` (tree + root), `PORTAL_MAX_VALUES`,
`PORTAL_MAX_ACTIONS` (each ≥ 1), `PORTAL_TEXT_VALUES` (including zero), `PORTAL_TEXT_MAX`
and `PORTAL_PATH_MAX` (longest dotted id + 1). *Acceptance:* defines match the tree and only text
values occupy text slots.
*Source:* `portal/__init__.py` (`to_code`).

**PTL-V-8** An action shall have a unique key per node (`[a-z][a-z0-9_]*`), a non-empty label, and
`decimals` (0..6, default 2) only on a number; a select's known YAML options shall each be under 64
UTF-8 bytes without NUL. *Acceptance:* duplicate key, bad key, empty label, `decimals` on a non-number,
an oversized option are rejected. *Source:* `portal/__init__.py:198-203`, `:603-635`, `:710-712`,
`:1167-1181`.

### 12.4 Wire format and validator (PTL-WIRE, PTL-SCH)

**PTL-WIRE-1** The envelope shall carry `schema_version` 2, `seq`, `series_legend`, `served_by`,
`peers` `[]`, `links`, then `path` and `ancestor_role` only with `?path=`, then `tree`, in that order.
*Acceptance:* the core's output is byte-identical to the golden fixtures.
*Source:* `portal/portal_core.h:1554-1626`.

**PTL-WIRE-2** `seq` shall start at 1, advance by one (wrapping 0 → 1) whenever the fingerprint
changes, and the fingerprint shall cover readings and derived states, `absent_when` verdicts, action
`value`/`enabled`/`result.state`/`result.code` and `links`, never ages.
*Acceptance:* age alone leaves `seq`; a reading, a stale crossing, an action value, enabled or result
change and an AP change each advance it.
*Source:* `portal/portal.cpp:177`, `:366-387`; `portal/portal_core.h:1642-1703`.

**PTL-WIRE-3** `series_legend` shall be the four-entry object iff the emitted (possibly narrowed)
tree carries a series, else `null`. *Acceptance:* per §5.1, incl. narrowing and all-absent series.
*Source:* `portal/portal_core.h:1226-1263`, `:1554-1626`.

**PTL-WIRE-4** `served_by` shall report identity `ok` with YAML `owns` only when `board`, `node_id`
and `mac` are all set, else nulls, `unknown`, `no_identity`, `owns: []`.
*Acceptance:* the no-identity fixture. *Source:* `portal/portal_core.h:1468-1519`.

**PTL-WIRE-5** Each node shall carry the §5.3 keys in order and derive its state by the §5.3 rules and
precedence. *Acceptance:* the resolve and precedence cases of PS-M1-07, PS-M6-05, PS-M6-06.
*Source:* `portal/portal_core.h:814-888`, `:1399-1466`.

**PTL-WIRE-6** Each value shall carry the v2 keys plus `level`; finite numbers keep their magnitude;
a non-finite reading is SNA with `value: null`, never cast to an integer. An empty text reading is
SNA too (`value_not_available`): a text_sensor has no NaN, so `""` is how a source such as uds
reports no data. Value ages use one clock (`millis()`) for the publish stamp and the sample. An age
counts from the publish, including a binary_sensor's first state and the first one after an
invalidation; a binary_sensor republishing an unchanged state does not reset it.
*Acceptance:* large finite numbers keep magnitude; non-finite series elements are `s`/null; an empty
text is absent, not ok; a publish after the loop pass started has age 0, not a wrapped age.
*Source:* `portal/portal_core.h:482-549` (`number_float`), `:946-1011` (`write_value`), `:1142-1221` (`write_series_with`).

**PTL-WIRE-7** Each action entry shall carry the seven v2 keys then `control`, `value`, `options`,
`min`, `max`, `step`, `unit`, `result` with the §5.4 types (`min`/`max`/`step` numbers for a number,
`null` otherwise; `options` only for a select).
*Acceptance:* one entry per control matches §5.4 key order and types and validates.
*Source:* `portal/portal_core.h:1297-1383`.

**PTL-WIRE-8** A result shall be `{state, why, age_ms, value}` with `why` always an object:
`running`/`queued`, `accepted`/`applied`, `refused`/one of the six refusal codes.
*Acceptance:* every refusal code has its wire name; `running` and `refused` carry a why object.
*Source:* `portal/portal_core.h:212-246`, `:1386-1397`.

**PTL-SCH-1** `validate_envelope` shall never raise and shall return a list of violations; the CLI
shall exit 0 iff every file is readable JSON and valid, 1 otherwise, and `-q` shall suppress `OK`.
*Acceptance:* garbage and mangled envelopes return violations; exit codes 0/1.
*Source:* `script/portal_schema.py:1886-1895`, `:2063-2096`.

**PTL-SCH-2** Envelope, `served_by`, peer, node, value, series, action, result, why, provenance,
`ancestor_role` and `links` key sets shall be closed (`unknown_key`; a missing required key is
`missing_key`), with exactly the §5.6 optional keys. *Acceptance:* an extra key at every level is
`unknown_key`. *Source:* `script/portal_schema.py:1313-1326` and its callers.

**PTL-SCH-3** Older v2 envelopes shall pass: no `links`, seven-key actions, `series.class: null`,
non-empty `peers`, every v2 state under its rules, no `level`.
*Acceptance:* each is valid. *Source:* `script/portal_schema.py:1175-1268`, `:1417-1505`, `:1886-2031`.

**PTL-SCH-4** The validator shall not check key order. *Acceptance:* a reordered envelope is valid.
*Source:* `script/portal_schema.py:1313-1326`.

**PTL-SCH-5** Every rule of §5 (incl. `series_legend`, `links` shape, action extension types,
`unknown_control`, number `min`/`max`/`step` non-null) shall have its violation code.
*Acceptance:* one rejecting case per rule. *Source:* `script/portal_schema.py:878-1312`, `:1810-1885`.

**PTL-SCH-6** The v1.5 rules of §5.6 (`unknown_level`, `level_without_reading`,
`node_ok_with_limit`, `limit_evidence_mismatch`, `not_requested_inconsistent`,
`switched_off_inconsistent`) shall apply only when their key or code is present.
*Acceptance:* one rejecting case each; envelopes without `level` pass.
*Source:* `script/portal_schema.py:1700-1757`.

### 12.5 Routes and state transport (PTL-HTTP)

**PTL-HTTP-1** The portal shall claim GET `/`, GET `/api/v1/state` (query ignored for matching), the
POST action route per PTL-ACT-1, and, only while the AP is active, every other GET (PTL-AP-2); no
other method or path. *Acceptance:* the route table of PS-M2-05.
*Source:* `portal/portal_core.h:2320-2361`; `portal/portal.cpp:512-518`.

**PTL-HTTP-2** `GET /` shall answer 200 with the gzipped asset, `text/html; charset=utf-8`,
`Content-Encoding: gzip`, `Cache-Control: no-store`, `X-Content-Type-Options: nosniff` and the CSP
`default-src 'self'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; connect-src 'self'`.
*Acceptance:* those headers on the response. *Source:* `portal/portal.cpp:705-718`.

**PTL-HTTP-3** `GET /api/v1/state` shall answer 400 when the query is at least the generated
capacity, not extractable, carries neither `path` nor `after`, or `after` is not a decimal uint32.
*Acceptance:* `?x=1`, `?after=abc`, `?after=-1`, `?after=4294967296` and an over-capacity query → 400;
the longest configured `path` with `after=4294967295` in either order → 200.
*Source:* `portal/portal.cpp:641-677`; `portal/portal.h:251`; `portal/portal_core.h:1706-1719`.

**PTL-HTTP-4** A `path` naming no node shall answer 404, checked before `after`; `after` equal to the
snapshot's `seq` shall answer 204. *Acceptance:* `?path=nope&after=<seq>` → 404; `?after=<seq>` → 204.
*Source:* `portal/portal.cpp:679-689`; `portal/portal_core.h:890-898`.

**PTL-HTTP-5** If the requested generation is unavailable within 100 ms, the state route shall
answer 503 with an empty body. *Acceptance:* with the sampler stalled, GET → 503.
*Source:* `Portal::request_snapshot_()`, `Portal::serve_state_()`.

**PTL-HTTP-6** The state body shall stream chunked JSON (`Cache-Control: no-store`) in frames of
at most 4096 bytes from the snapshot for that request's generation. The next request can replace
the snapshot once the serialized httpd task finishes streaming. Series providers still supply
elements on the httpd task during rendering, outside the generation handoff. A failed chunk
send ends the response. *Acceptance:* a > 4096-byte tree spans frames and validates, a flush failure propagates,
and changes to the source entities do not affect the frozen verdicts and links.
*Source:* `Portal::request_snapshot_()`, `Portal::serve_state_()`; `core::ChunkWriter`.

### 12.6 AP fallback (PTL-AP)

**PTL-AP-1** The AP shall count as active only when `captive_portal` is compiled
(`USE_CAPTIVE_PORTAL`) and `global_captive_portal->is_active()`. *Acceptance:* without
`captive_portal` no redirect is ever claimed and `links` is `[]`.
*Source:* `portal/portal.cpp:520-526`.

**PTL-AP-2** While the AP is active, every GET other than `/`, `/api/v1/state`, `/wifi`,
`/config.json` and `/wifisave` shall be answered `302` with `Location: http://<soft-AP IP>/` and
`Cache-Control: no-store`; POST shall never be redirected.
*Acceptance:* `/generate_204`, `/hotspot-detect.html`, `/connecttest.txt` and an arbitrary path → 302;
the three captive routes are not claimed; the action route still works.
*Source:* `portal/portal_core.h:2327-2337`; `portal/portal.cpp:528-541`.

**PTL-AP-3** `links` shall be `[{"rel":"wifi_setup","label":"WiFi setup","href":"/wifi"}]` while the
AP is active at the last `sample_()`, else `[]`, emitted before `path` and `tree`; a change shall
advance `seq`. *Acceptance:* per PS-M2-13.
*Source:* `portal/portal.cpp:361`; `portal/portal.h:240-241`; `portal/portal_core.h:1598-1610`.

### 12.7 Acceptance criteria (PTL-G, PTL-M0 … PTL-M6)

Each §9 row is one requirement: `PTL-<label>` = `PS-<label>`, its *criterion* column the shall
sentence and acceptance, its *tier* the tier. They are not repeated here; §12.8 traces them.
53 IDs: PTL-G-01..03, PTL-M0-01, PTL-M1-01..12, PTL-M2-01..13, PTL-M3-01..10, PTL-M4-01..03,
PTL-M5-01..02, PTL-M6-01..09.

### 12.8 Traceability

Host tests are named as the harness prints them. `tests/host/test_portal_core.cpp`,
`test_portal_actions.cpp`, `test_portal_limits.cpp` and `test_portal_review_b2.cpp` run the
freestanding `portal_core.h`; `tests/host/test_glue_portal.cpp` runs the real `portal.h`/`portal.cpp`
(generated by `tests/host/generate_portal_runtime.py`) against `tests/host/portal_stubs.h`, and its
tests drive `handleBody`/`handleRequest` and schedule `loop()` through the host wake and semaphore
stubs. The stub's
`authenticate()` returns the request's `authenticated` flag and counts its calls
(`authentication_calls`); it checks no Digest arithmetic, so the real round trip is bench work.
Its `millis()` is settable (`portal_test_now_ms`) and its entity methods can run a hook
(`on_call`). The same file is built twice more: `test_glue_portal_no_ap.cpp` without
`USE_CAPTIVE_PORTAL` and `test_glue_portal_no_auth.cpp` without `USE_WEBSERVER_AUTH`.
`tests/portal/test_origin_guard.py` compiles `tests/host/portal_origin_probe.cpp` against the
installed ESPHome's origin policy. `tests/portal/test_page_actions.py` and `test_page_core.py` skip
without `node`. `tests/portal/test_handler_rules.py` and parts of `test_asset.py` are static (grep)
checks of the code shape. Compile fixtures: `tests/components/portal/test-minimal.esp32-c6-idf.yaml`,
`test.esp32-c6-idf.yaml`, `test-asset.esp32-c6-idf.yaml` (in the CI matrix); they prove generation
and compilation, not behavior. Bench steps are in `tests/portal/BENCH.md`; bench-pending work is in
[#83](https://github.com/kipp-ing/ESPCars/issues/83) and [#143](https://github.com/kipp-ing/ESPCars/issues/143),
open review rows in [#137](https://github.com/kipp-ing/ESPCars/issues/137).
Status: **covered**, **partial** (the GAP line names the rest), **GAP (host|compile|bench)**.

| ID | Test(s) | Status |
|---|---|---|
| PTL-ACT-1 | `tests/portal/test_schema.py::test_zero_entity_keys_is_rejected`, `::test_two_entity_keys_is_rejected`, `::test_each_control_type_is_accepted`; `tests/portal/test_config_full.py::test_action_bound_to_a_missing_entity_is_rejected`, `::test_action_bound_to_the_wrong_domain_is_rejected`; `tests/portal/test_codegen.py::test_actions_storage_follows_declared_actions`; `tests/host/test_portal_actions.cpp: actions_ps_m3_02_post_route_is_not_claimed_without_actions` | covered |
| PTL-ACT-2 | `tests/host/test_glue_portal.cpp: portal_s4_declared_controls_dispatch_once_on_loop` (switch `true`/`false`, button, select, number: one matching stub call with the parsed value after `loop()`, no other entity touched) | covered |
| PTL-ACT-3 | `tests/portal/test_asset.py::test_entity_calls_are_not_made_from_the_request_handler` (scans `handleRequest`/`handleBody`/`canHandle`, `serve_action_` and the other request-side helpers, asserts each was found, and bans `perform_action_(`/`run_actions_(` there; resolves D12); `tests/host/test_glue_portal.cpp: portal_s4_declared_controls_dispatch_once_on_loop` (POST from a second thread → 202, entity unchanged and result `running`/`queued`; `loop()` → each of the four controls' calls runs on the loop thread while a helper thread can take the mutex, result `accepted`/`applied`) | covered |
| PTL-ACT-4 | `tests/host/test_portal_actions.cpp: actions_ps_m3_04_busy_is_409_and_not_recorded`; `tests/host/test_glue_portal.cpp: portal_b2_form_nul_preserves_busy_result` (202 then 409 through the real handler, result stays `RUNNING`), `portal_s4_busy_preserves_first_command_and_calls_once` (409 `{"error":"busy"}`, state unchanged, exactly one entity call across two `loop()`s), `portal_s4_contended_loop_defers_pending_command_as_is` (a contended `loop()` defers the call to a later pass, §6.2 Execution), `portal_s4_disable_while_pending_overwrites_running_as_is` (a disable while pending records `refused`/`disabled` over `running` and the queued call still runs, §6.2 Execution) | covered |
| PTL-ACT-5 | `tests/portal/test_origin_guard.py::test_portal_origin_policy_before_dispatch_and_body` (parametrized over the three policies; the probe request carries no method, so the verdict holds for GET and POST alike, §6) | covered |
| PTL-ACT-6 | `tests/host/test_glue_portal.cpp`: `portal_s4_action_route_requires_digest`, `portal_s4_auth_precedes_unknown_route_as_is`, inverted `portal_s4_actions_without_auth_are_refused` and `portal_s4_digest_replay_is_refused`; added `portal_digest_mismatched_uri_is_refused_before_authentication`, `portal_digest_nonce_count_must_increase_and_failed_auth_does_not_consume_it`, `portal_digest_unknown_expired_and_evicted_nonces_are_refused`, `portal_digest_malformed_or_ambiguous_replay_fields_are_refused`, `portal_digest_refused_nonce_with_valid_credentials_is_marked_stale`, `portal_digest_refusals_log_their_reason`, `portal_digest_new_challenges_prefer_expired_and_unused_slots`, `portal_digest_uri_binds_the_query_string`; `test_glue_portal_no_auth.cpp`: inverted `portal_s4_build_without_auth_support_refuses_actions`. | partial. **GAP (bench)**: real Digest round trip and replay against `web_server_idf`, including changed route/body and repeated nonce/count (#187; PS-M2-09, #143). |
| PTL-ACT-7 | `tests/host/test_portal_actions.cpp: actions_ps_m2_05_malformed_action_paths_are_not_claimed`; `tests/host/test_glue_portal.cpp: portal_s4_unknown_actions_leave_tree_and_sequence_unchanged` | covered |
| PTL-ACT-8 | `tests/portal/test_handler_rules.py::test_action_route_answers_503_without_recording_on_lock_timeout` (static); `tests/host/test_glue_portal.cpp: portal_s4_mutex_timeout_records_nothing` (mutex held by another thread: POST waits 200 ms → 503, empty body, no slot, state unchanged); page retry: `tests/portal/test_page_actions.py::test_action_post_retries_only_on_503_and_is_bounded` | covered |
| PTL-ACT-9 | `tests/host/test_portal_actions.cpp: actions_ps_m3_04_switch_json_accepts_bool`, `actions_ps_m3_04_wrong_json_type_is_400_wrong_type`, `actions_ps_m3_04_unparseable_or_missing_value_is_400_invalid_body`, `actions_ps_m3_04_button_accepts_empty_and_empty_object`, `actions_ps_m3_04_number_range_and_non_finite`, `actions_ps_m3_04_select_unknown_option_is_422`, `actions_ps_m3_04_body_over_256_bytes_is_400_body_too_large`, `actions_ps_m3_04_disabled_is_409_recorded_disabled`, `actions_ps_m3_04_busy_is_409_and_not_recorded`, `actions_ps_m3_04_form_body_per_control`, `actions_ps_m3_04_evaluation_has_no_side_effect_on_the_sample`; `tests/host/test_glue_portal.cpp: portal_s4_button_refuses_nonempty_objects_and_forms` (inverted #188 pin: keyed JSON and nonempty form bodies → 400, no press; empty and `{}` still press); `tests/host/test_portal_actions.cpp: actions_json_surrogate_pairs_decode_and_lone_halves_refuse`, `actions_json_skipped_literals_are_case_sensitive` | covered |
| PTL-ACT-10 | `tests/host/test_portal_review_b2.cpp: portal_b2_json_nul_cannot_alias_key_or_select_option`, `portal_b2_oversized_utf8_request_does_not_echo_a_partial_character`, `portal_b2_form_decoder_rejects_nul_and_overflow_without_a_prefix`; `tests/host/test_glue_portal.cpp: portal_b2_decoded_form_nul_cannot_alias_select_option` | covered |
| PTL-ACT-11 | `tests/host/test_glue_portal.cpp: portal_b2_dynamic_select_overflow_is_disabled_without_partial_utf8`, `portal_b2_select_exact_byte_capacity_preserved`, `portal_b2_dynamic_select_state_overflow_is_unavailable`, `portal_s4_number_nan_is_disabled_with_reason`; `tests/host/test_portal_actions.cpp: actions_ps_m3_03_select_and_number_without_state_are_disabled_entity_unavailable`, `actions_ps_m3_03_switch_and_button_are_always_enabled` | covered |
| PTL-ACT-12 | `tests/host/test_portal_actions.cpp: actions_ps_m3_03_result_is_emitted_per_5_5`, `actions_ps_m3_05_fingerprint_follows_value_enabled_result_but_not_age`; `tests/host/test_glue_portal.cpp: portal_b2_decoded_form_nul_cannot_alias_select_option` (result JSON carries the code), `portal_s4_post_response_matches_next_snapshot` (exact `{"seq","node","key","result"}` with `age_ms` 0 and `no-store` for a refused and an accepted POST, `seq` equal to the next snapshot's, the snapshot's `age_ms` 250 after the stub clock advanced 250 ms, `accepted`/`applied` after `loop()`), `portal_s4_entity_ignored_call_still_reports_applied_as_is` (`accepted`/`applied` although the entity ignored the call, §5.5) | covered. `portal_sample_precedes_pending_action_in_the_same_pass` covers the queued-to-applied sequence across requests. |
| PTL-ACT-13 | `tests/portal/test_daumen.py::test_ui_hints_json_shape`, `::test_codegen_injects_hints_into_a_web_asset_with_the_token` (hints reach the page); `tests/portal/test_codegen.py::test_action_calls_ignore_page_only_hints` | covered |
| PTL-ACT-14 | `tests/portal/test_daumen.py::test_before_accepts_and_types_select_number_switch`, `::test_before_rejections`, `::test_before_on_itself_is_rejected`, `::test_unknown_ref_error_lists_the_valid_ones`, `::test_before_select_value_must_be_an_option`, `::test_before_number_value_must_be_in_range`, `::test_borrow_before_select_value_must_be_an_option` | covered |
| PTL-ACT-15 | `tests/portal/test_page_actions.py::test_failed_prerequisite_aborts_main_action_with_visible_error` (parametrized over nine failure scenarios incl. `late`, `refused`, `timeout`), `::test_prerequisites_complete_in_order_before_main_action` | covered |
| PTL-ACT-16 | `tests/portal/test_handler_rules.py::test_shutdown_destroys_nothing_the_httpd_task_uses`, `::test_mutex_is_created_once_and_never_deleted_anywhere`, `::test_post_body_state_is_reset_per_request` (static), `tests/host/test_glue_portal.cpp: portal_aborted_upload_cannot_supply_a_reused_request` | partial. **GAP (bench)**: POST loop across an OTA/restart, no crash (`tests/portal/BENCH.md`, #143). |
| PTL-V-1 | `tests/test_platform_limits.py::test_platform_rejected` (parametrized over `portal`) | covered |
| PTL-V-2 | `tests/portal/test_config_full.py::test_portal_with_web_server_is_rejected`, `::test_portal_without_web_server_loads_with_captive_portal_and_ap`; `tests/portal/test_codegen.py::test_web_server_base_is_loaded_and_web_server_is_not` | covered |
| PTL-V-3 | `tests/portal/test_schema.py::test_ota_wedging_ports_are_rejected`, `::test_in_range_ports_are_accepted`, `::test_out_of_range_ports_are_rejected`; `tests/portal/test_codegen.py::test_port_reaches_web_server_base`, `::test_default_port_is_80` | covered |
| PTL-V-4 | `tests/portal/test_config_full.py::test_missing_web_asset_is_rejected_naming_the_path`, `::test_existing_web_asset_is_accepted_relative_to_the_yaml` | covered |
| PTL-V-5 | `tests/portal/test_schema.py::test_auth_is_required_with_actions`, `::test_auth_empty_username_or_password_is_rejected`, `::test_auth_requires_both_credentials`, `::test_protect_key_no_longer_exists`; `tests/portal/test_codegen.py::test_auth_emits_both_webserver_auth_defines`, `::test_no_auth_means_no_auth_defines` | covered |
| PTL-V-6 | `tests/portal/test_config_full.py::test_portal_registers_three_tcp_sockets` | covered |
| PTL-V-7 | `tests/portal/test_codegen.py::test_feature_and_sizing_defines`, `::test_sizing_defines_are_at_least_one`, `::test_text_slots_are_dense_across_nodes`; `tests/portal/test_review_b2.py::test_path_capacity_follows_longest_dotted_id` | covered |
| PTL-V-8 | `tests/portal/test_schema.py::test_duplicate_action_key_on_one_node_is_rejected`, `::test_same_action_key_on_different_nodes_is_accepted`, `::test_bad_action_key_pattern_is_rejected`, `::test_action_label_is_required_and_non_empty`, `::test_decimals_on_a_non_number_action_is_rejected`, `::test_number_decimals_range`, `::test_empty_actions_list_is_rejected`; `tests/portal/test_review_b2.py::test_select_option_capacity_rejected`, `::test_select_option_capacity_accepted` | covered |
| PTL-WIRE-1 | `tests/portal/test_envelope_parity.py::test_core_output_is_byte_identical_to_the_golden_fixture`, `::test_envelope_wire_basics_in_every_fixture`, `::test_narrowed_fixture_carries_path_and_ancestor_role_before_tree`; `tests/host/test_portal_core.cpp: write_envelope_ancestor_role_emission_order_is_path_then_ancestor_role_then_tree`, `write_envelope_full_envelope_emits_neither_path_nor_ancestor_role` | covered |
| PTL-WIRE-2 | `tests/host/test_portal_core.cpp: fingerprint_is_unchanged_when_only_age_advances_within_budget`, `fingerprint_republished_unchanged_value_does_not_change_fingerprint_even_though_age_resets`, `fingerprint_changes_when_a_reading_changes`, `fingerprint_changes_when_age_crosses_the_stale_threshold`; `tests/host/test_portal_actions.cpp: actions_ps_m3_05_fingerprint_follows_value_enabled_result_but_not_age`, `actions_ps_m3_05_number_and_select_state_change_the_fingerprint`, `actions_ps_m2_13_a_change_in_links_advances_the_fingerprint`; `tests/host/test_portal_limits.cpp: portal_fingerprint_follows_an_absent_when_verdict`; `tests/host/test_glue_portal.cpp: portal_b2_link_count_is_frozen_until_the_next_request` (seq 1 → 2), `portal_s4_sequence_wraps_to_one`, `portal_sequence_changes_for_sampled_staleness_but_not_unseen_flips` | covered |
| PTL-WIRE-3 | `tests/host/test_portal_core.cpp: write_envelope_series_legend_is_null_when_no_node_carries_a_series`, `write_envelope_series_legend_is_the_full_closed_object_when_a_series_is_present`, `write_envelope_series_legend_is_present_even_when_the_only_series_is_fully_unbound`, `write_envelope_path_narrowing_onto_a_subtree_without_series_yields_null_legend`, `write_envelope_path_narrowing_onto_the_series_bearing_node_yields_the_legend`, `write_envelope_path_narrowing_onto_an_ancestor_of_the_series_bearing_node_yields_the_legend`, `case15_series_legend_is_null_when_every_series_carrying_node_is_absent` | covered |
| PTL-WIRE-4 | `tests/portal/test_envelope_parity.py::test_no_identity_fixture_follows_5_2`; `tests/portal/test_wire_schema.py::test_no_identity_envelope_is_valid_when_consistent` | covered |
| PTL-WIRE-5 | `tests/host/test_portal_core.cpp: resolve_*` (22 cases), `write_envelope_never_emits_state_down_and_reports_unknown_no_rail_instrument`; `tests/host/test_portal_limits.cpp: portal_precedence_*`, `portal_on_demand_*`, `portal_absent_beats_not_requested` | covered |
| PTL-WIRE-6 | `tests/host/test_portal_review_b2.cpp: portal_b2_large_finite_numbers_keep_magnitude`, `portal_b2_nonfinite_series_are_sna_without_float_to_int_cast`; `tests/host/test_portal_limits.cpp: portal_value_emits_level_after_the_v2_keys`, `portal_level_is_null_without_limits_and_without_a_reading`; `tests/host/test_portal_core.cpp: write_envelope_boolean_true_renders_as_json_true_with_null_raw`, `write_envelope_never_published_value_is_sna_null_value_not_available`; `tests/host/test_glue_portal.cpp: portal_empty_text_is_not_available`, `portal_publish_after_loop_start_is_not_stale`, `portal_binary_sensor_age_counts_from_first_publish_and_republish`; `tests/host/test_portal_core.cpp: resolve_empty_text_is_degraded_unless_unknown_when_matches_it` | covered |
| PTL-WIRE-7 | `tests/host/test_portal_actions.cpp: actions_ps_m3_03_switch_entry_matches_spec_5_4_exactly`, `actions_ps_m3_03_button_has_null_body_and_null_value`, `actions_ps_m3_03_select_carries_options_and_string_value`, `actions_ps_m3_03_number_carries_min_max_step_unit_with_decimals`; `tests/portal/test_envelope_parity.py::test_actions_fixture_has_the_spec_key_order_and_values`, `::test_actions_scenario_matches_the_reviewed_golden` | covered |
| PTL-WIRE-8 | `tests/host/test_portal_actions.cpp: actions_ps_m3_03_result_is_emitted_per_5_5`, `actions_ps_m3_03_running_and_refused_results_have_a_why_object`, `actions_ps_m3_03_every_refusal_code_has_its_wire_name`; `tests/portal/test_wire_schema.py::test_results_are_valid`, `::test_every_refusal_code_is_accepted` | covered |
| PTL-SCH-1 | `tests/portal/test_wire_schema.py::test_validate_never_raises_on_garbage`, `::test_validate_never_raises_on_mangled_valid_envelopes`, `::test_cli_exit_codes`, `::test_cli_quiet_suppresses_ok_lines` | covered |
| PTL-SCH-2 | `tests/portal/test_wire_schema.py::test_key_sets_are_closed`, `::test_rule_has_a_rejecting_case` (`missing_key` rows) | covered |
| PTL-SCH-3 | `tests/portal/test_wire_schema.py::test_older_v2_envelopes_pass`, `::test_v2_only_states_remain_valid_where_their_rules_hold`, `::test_action_without_extension_keys_is_valid`; `tests/portal/test_wire_v15.py::test_an_envelope_without_level_still_passes` | covered |
| PTL-SCH-4 | `tests/portal/test_wire_schema.py::test_key_order_is_not_checked` | covered |
| PTL-SCH-5 | `tests/portal/test_wire_schema.py::test_rule_has_a_rejecting_case`, `::test_action_rule_has_a_rejecting_case`, `::test_links_rejecting_cases`, `::test_each_control_entry_is_valid` | covered |
| PTL-SCH-6 | `tests/portal/test_wire_v15.py` (all 13 tests) | covered |
| PTL-HTTP-1 | `tests/host/test_portal_actions.cpp: actions_ps_m2_05_match_route_claims_exactly_the_three_routes`, `actions_ps_m2_05_malformed_action_paths_are_not_claimed`, `actions_ps_m2_05_ap_inactive_matcher_is_unchanged_by_the_ap_flag_default` | covered |
| PTL-HTTP-2 | `tests/host/test_glue_portal.cpp: portal_s4_frontend_headers_and_bytes` | covered |
| PTL-HTTP-3 | `tests/host/test_portal_core.cpp: parse_after_accepts_zero_and_uint32_max`, `parse_after_rejects_overflow_by_exactly_one`, `parse_after_rejects_empty_string`, `parse_after_rejects_trailing_garbage`, `parse_after_rejects_a_minus_sign`, `parse_after_rejects_a_leading_plus_sign`; `tests/host/test_portal_actions.cpp: actions_ps_m2_08_parse_after_accepts_only_decimal_uint32`; `tests/host/test_glue_portal.cpp: portal_b2_configured_long_paths_with_after_are_served`, `portal_s4_state_query_errors_and_path_precedence` (a valid `after=0&…` query of exactly the capacity → 400 before any copy, one byte shorter → 200) | covered |
| PTL-HTTP-4 | `tests/host/test_portal_core.cpp: has_node_true_for_a_known_deep_path`, `has_node_false_for_an_unknown_path`, `has_node_false_for_the_empty_string`, `has_node_is_case_sensitive`; `tests/host/test_glue_portal.cpp: portal_s4_state_query_errors_and_path_precedence` | covered |
| PTL-HTTP-5 | `tests/portal/test_handler_rules.py::test_state_route_503_when_the_snapshot_cannot_be_taken` (static: counts the 503 strings); `tests/host/test_glue_portal.cpp: portal_s4_mutex_timeout_records_nothing` (sample blocked by held action mutex: GET → 503, empty body); `portal_request_timeout_rejects_late_generation_and_recovers` (including a late semaphore signal) | covered |
| PTL-HTTP-6 | `tests/host/test_portal_core.cpp: chunkwriter_*` (6 cases), `write_envelope_of_a_large_tree_spans_multiple_chunk_boundaries`, `write_envelope_propagates_a_flush_failure`; `tests/portal/test_envelope_parity.py::test_large_scenario_crosses_the_4096_byte_frame_boundary`; `tests/host/test_glue_portal.cpp: portal_b2_absence_snapshot_is_frozen_from_main_loop`, `portal_b2_link_count_is_frozen_until_the_next_request` | covered |
| PTL-AP-1 | `tests/host/test_portal_actions.cpp: actions_ps_m2_05_ap_inactive_matcher_is_unchanged_by_the_ap_flag_default`; `tests/host/test_glue_portal_no_ap.cpp: portal_s4_without_captive_portal_never_redirects_or_links` (production binding built without `USE_CAPTIVE_PORTAL`, AP source active); `tests/portal/test_codegen.py::test_minimal_compile_fixture_has_no_captive_portal` (the CI `test-minimal` fixture emits no `USE_CAPTIVE_PORTAL`) | covered |
| PTL-AP-2 | `tests/host/test_portal_actions.cpp: actions_ps_m2_05_ap_active_claims_the_three_routes_plus_every_other_get_as_redirect`, `actions_ps_m2_12_post_is_never_redirected_and_the_action_route_keeps_working_in_ap_mode`; `tests/host/test_glue_portal.cpp: portal_s4_ap_redirect_response` | covered |
| PTL-AP-3 | `tests/host/test_portal_actions.cpp: actions_ps_m2_13_links_empty_without_ap_and_wifi_entry_with_ap`, `actions_ps_m2_13_links_precede_path_and_tree_when_narrowed`, `actions_ps_m2_13_a_change_in_links_advances_the_fingerprint`; `tests/host/test_glue_portal.cpp: portal_b2_link_count_is_frozen_until_the_next_request`; `tests/portal/test_wire_schema.py::test_links_empty_and_wifi_entry_are_valid`, `::test_links_rejecting_cases` | covered |
| PTL-G-01 | `script/check.sh` (CI) | covered |
| PTL-G-02 | `tests/portal/test_asset.py::test_our_own_files_carry_nothing_private`, `::test_page_has_no_private_marker`; `tests/portal/test_envelope_parity.py::test_fixtures_are_fictional`; `script/check_no_private_data.py` | partial. Review only: "no existing component's files change", commit and PR text. |
| PTL-G-03 | `tests/test_build_components/test_composer.py::test_ci_coverage_and_unique_builds`, `tests/clang_tidy/test_runner.py::test_q5_matrix_covers_every_compile_fixture` | covered |
| PTL-M0-01 | `tests/portal/test_asset.py::test_spec_exists_and_is_neutral` | covered |
| PTL-M1-01 | `tests/portal/test_asset.py::test_component_layout_exists`, `::test_portal_core_includes_only_the_freestanding_headers`, `::test_portal_core_allocates_nothing`; host build of `tests/host/test_portal_core.cpp` | covered |
| PTL-M1-02 | `tests/portal/test_schema.py` (rules of §4.1, §4.3–§4.5: segments, keys, duplicates, exclusivity, evidence-gated codes, budget derivation and every null spelling, binary cadence/budget, series, roles, `unknown_when`/`trust_from`, `text_max`, ports); `tests/portal/test_review_b2.py` (boundaries) | covered |
| PTL-M1-03 | `tests/portal/test_config_full.py::test_owns_entry_naming_no_node_is_rejected`, `::test_owns_duplicate_is_rejected`, `::test_complete_identity_without_owns_is_rejected`, `::test_complete_identity_with_empty_owns_is_rejected`, `::test_compiled_isotp_does_not_force_owns`, `::test_compiled_isotp_does_not_satisfy_identity`, `::test_resolved_owns_equal_yaml` (and the accepting cases) | covered |
| PTL-M1-04 | `tests/portal/test_registry.py` (all 20 tests, incl. `::test_unknown_provider_is_rejected_naming_it` and `::test_shipped_provider_registries_are_exact`: the shipped absent registry is exactly `{switch_off}` and the series registry empty, in a fresh import; resolves D11); `tests/portal/test_daumen.py::test_switch_off_defaults_absent_to_switched_off_and_keeps_values`, `::test_switch_off_rejects_extra_args_and_needs_a_source` | covered |
| PTL-M1-05 | `tests/portal/test_codegen.py::test_root_label_reaches_the_firmware`; `tests/portal/test_schema.py::test_root_label_override`, `::test_root_label_must_not_be_empty`; `tests/host/test_portal_core.cpp: is_skeleton_node_marks_the_car_root_skeleton_above_an_owned_subtree`, `has_node_true_for_the_root_itself` | covered |
| PTL-M1-06 | `tests/portal/test_config_full.py::test_pack_index_base_*` (5), `::test_null_frame_*` (2), `::test_duplicate_submodule_position_is_rejected`, `::test_distinct_submodule_positions_are_accepted`, `::test_submodule_position_without_submodule_size_is_rejected`, `::test_submodule_size_without_any_position_is_accepted`; `tests/portal/test_schema.py::test_submodule_position_must_be_positive`, `::test_submodule_size_must_be_positive` | covered |
| PTL-M1-07 | `tests/host/test_portal_core.cpp` (all 106 cases, ASan/UBSan by default `SAN` in `tests/host/Makefile`) | covered |
| PTL-M1-08 | `tests/portal/test_envelope_parity.py::test_core_output_is_byte_identical_to_the_golden_fixture`, `::test_every_emitted_scenario_validates`, `::test_cli_validates_all_fixtures`; `tests/portal/test_wire_schema.py::test_golden_fixtures_validate` | covered |
| PTL-M1-09 | `tests/portal/test_wire_schema.py` (all 24 tests) | covered |
| PTL-M1-10 | `tests/portal/test_codegen.py::test_web_asset_replaces_the_embedded_bytes`, `::test_default_asset_is_the_gzip_of_index_html`; `tests/portal/test_config_full.py::test_missing_web_asset_is_rejected_naming_the_path` | covered |
| PTL-M1-11 | `tests/portal/test_asset.py::test_page_fits_64_kib_gzipped`, `::test_page_has_no_external_resource`, `::test_page_has_no_private_marker`, `::test_page_kinds_contain_the_neutral_nouns` | covered |
| PTL-M1-12 | compile fixture `tests/components/portal/test-minimal.esp32-c6-idf.yaml` (CI matrix) | covered (compile) |
| PTL-M2-01 | `tests/portal/test_asset.py::test_no_own_httpd_in_the_component`, `::test_component_registers_via_web_server_base` | covered |
| PTL-M2-02 | `tests/portal/test_config_full.py::test_portal_with_web_server_is_rejected` | covered |
| PTL-M2-03 | `tests/portal/test_codegen.py::test_port_reaches_web_server_base`; `tests/portal/test_config_full.py::test_portal_without_web_server_loads_with_captive_portal_and_ap`; compile fixture `tests/components/portal/test.esp32-c6-idf.yaml` | covered |
| PTL-M2-04 | `tests/portal/test_codegen.py::test_auth_emits_both_webserver_auth_defines`, `::test_no_auth_means_no_auth_defines`, `::test_actions_without_auth_fail_with_migration_error`; `tests/portal/test_config_full.py::test_actions_without_auth_are_rejected`; `tests/portal/test_schema.py::test_auth_empty_username_or_password_is_rejected`, `::test_protect_key_no_longer_exists` | covered |
| PTL-M2-05 | `tests/host/test_portal_actions.cpp: actions_ps_m2_05_match_route_claims_exactly_the_three_routes`, `actions_ps_m2_05_malformed_action_paths_are_not_claimed`, `actions_ps_m2_05_ap_inactive_matcher_is_unchanged_by_the_ap_flag_default`, `actions_ps_m2_05_ap_active_claims_the_three_routes_plus_every_other_get_as_redirect` | covered |
| PTL-M2-06 | — | **GAP (bench)**: chunked full state validates on a board (`tests/portal/BENCH.md`, #143). |
| PTL-M2-07 | — | **GAP (bench)**: httpd stack high-water ≥ 1024 B after a full state (#143). |
| PTL-M2-08 | host parsing as PTL-HTTP-3/4 | partial. **GAP (bench)**: the §6.1 table on a board (#143). |
| PTL-M2-09 | — | **GAP (bench)**: GET open, POST 401 Digest with `seq` unchanged, `curl --digest` 202, no-action/no-auth image has no POST route (#143). |
| PTL-M2-10 | — | **GAP (bench)**: AP fallback page, state with `wifi_setup`, `/wifi`, `/config.json` (#143). |
| PTL-M2-11 | — | **GAP (bench)**: §8 numbers table is still `tbd`. |
| PTL-M2-12 | `tests/host/test_portal_actions.cpp: actions_ps_m2_05_ap_active_claims_the_three_routes_plus_every_other_get_as_redirect`, `actions_ps_m2_12_post_is_never_redirected_and_the_action_route_keeps_working_in_ap_mode` | partial. **GAP (bench)**: 302 with `Location` on a board, AP up and down (#143). |
| PTL-M2-13 | as PTL-AP-3 | covered |
| PTL-M3-01 | `tests/portal/test_schema.py::test_each_control_type_is_accepted`, `::test_all_four_controls_on_one_node`, `::test_zero_entity_keys_is_rejected`, `::test_two_entity_keys_is_rejected`, `::test_duplicate_action_key_on_one_node_is_rejected`, `::test_decimals_on_a_non_number_action_is_rejected`, `::test_bad_action_key_pattern_is_rejected` | covered |
| PTL-M3-02 | `tests/host/test_portal_actions.cpp: actions_ps_m3_02_node_without_actions_emits_empty_array`, `actions_ps_m3_02_post_route_is_not_claimed_without_actions`; `tests/portal/test_codegen.py::test_actions_storage_follows_declared_actions` | covered (bench part in #143) |
| PTL-M3-03 | as PTL-WIRE-7, PTL-ACT-11; `tests/portal/test_wire_schema.py::test_each_control_entry_is_valid`, `::test_disabled_select_without_state_is_valid` | covered |
| PTL-M3-04 | as PTL-ACT-9 | covered |
| PTL-M3-05 | `tests/host/test_portal_actions.cpp: actions_ps_m3_05_fingerprint_follows_value_enabled_result_but_not_age`, `actions_ps_m3_05_number_and_select_state_change_the_fingerprint` | partial. **GAP (bench)**: `?after=<old seq>` returns a body after a POST (#143). |
| PTL-M3-06 | — | **GAP (bench)**: switch, select and number round trip on a board (#143). |
| PTL-M3-07 | `tests/portal/test_handler_rules.py::test_action_route_answers_503_without_recording_on_lock_timeout` (static); `tests/host/test_glue_portal.cpp: portal_s4_unknown_actions_leave_tree_and_sequence_unchanged` (404, `seq` unchanged), `portal_s4_action_route_requires_digest` (401, `seq` unchanged), `portal_s4_mutex_timeout_records_nothing` (503, nothing recorded) | partial. **GAP (bench)**: 404, 401 with `seq` unchanged, 422 recorded on a board (#143). |
| PTL-M3-08 | `tests/portal/test_asset.py::test_page_renders_each_control`, `::test_page_sends_json_via_fetch_post`, `::test_page_script_parses_with_node`, `::test_page_shows_envelope_links_and_never_asks_for_get_credentials` | covered |
| PTL-M3-09 | as PTL-ACT-3 | covered |
| PTL-M3-10 | `tests/portal/test_page_core.py` (all 7 tests) | partial. **GAP (bench)**: focus kept and clocks counting on a board (#143). |
| PTL-M4-01 | compile fixture `tests/components/portal/test.esp32-c6-idf.yaml`; `tests/portal/test_asset.py::test_build_yamls_transmit_on_no_bus` | covered (compile) |
| PTL-M4-02 | compile fixture `tests/components/portal/test-asset.esp32-c6-idf.yaml` | covered (compile) |
| PTL-M4-03 | `tests/portal/test_asset.py::test_portal_user_guide_and_readme_entry_exist` | partial. Review only: the `portal` + `bench-pending` issue. |
| PTL-M5-01 | — | **GAP (bench)**: board by MAC, M4 image, previous image restored (#83, #143). |
| PTL-M5-02 | — | **GAP (bench)**: PS-M2-06..10, PS-M3-06..07 on that board, results in the PR (#83, #143). |
| PTL-M6-01 | `tests/portal/test_daumen.py::test_sensor_value_limit_rejections`, `::test_binary_value_rejects_numeric_limits_and_text_rejects_all`, `::test_binary_value_accepts_warn_when_and_bad_when`, `::test_full_v15_config_validates`, `::test_defaults_lang_en_expert_false_on_demand_false`; `tests/portal/test_review_b2.py::test_limit_must_fit_finite_float32`, `::test_finite_float32_limits_accepted` | covered |
| PTL-M6-02 | `tests/portal/test_daumen.py::test_confirm_only_hold_and_group_non_empty`, `::test_before_accepts_and_types_select_number_switch`, `::test_before_rejections`, `::test_before_on_itself_is_rejected`, `::test_unknown_ref_error_lists_the_valid_ones`, `::test_before_select_value_must_be_an_option`, `::test_before_number_value_must_be_in_range` | covered |
| PTL-M6-03 | `tests/portal/test_daumen.py::test_layout_rejections`, `::test_layout_accepts_empty_tabs_and_dotted_nodes`, `::test_lang_only_en_or_de`, `::test_borrow_rejects_unknown_action_and_checks_its_before`, `::test_borrow_before_select_value_must_be_an_option` | covered |
| PTL-M6-04 | `tests/portal/test_daumen.py::test_inject_replaces_every_token_escapes_lt_and_leaves_a_tokenless_page_alone`, `::test_codegen_injects_hints_into_a_web_asset_with_the_token`, `::test_codegen_embeds_a_tokenless_web_asset_unchanged`, `::test_codegen_builtin_page_gets_the_hints_iff_it_carries_the_token`, `::test_ui_hints_json_shape`, `::test_ui_hints_defaults_are_empty` | covered |
| PTL-M6-05 | `tests/host/test_portal_limits.cpp: portal_level_is_null_without_limits_and_without_a_reading`, `portal_level_above_and_below_are_strict`, `portal_level_bad_beats_warn_and_a_one_sided_limit_works`, `portal_level_boolean_bad_when_then_warn_when`, `portal_value_emits_level_after_the_v2_keys`, `portal_limit_degrades_the_node_with_value_level_reading_and_bound_evidence`, `portal_limit_worst_value_wins_and_a_tie_goes_to_the_first`, `portal_limit_evidence_bound_uses_the_shortest_decimals_and_bool_uses_when` | covered |
| PTL-M6-06 | `tests/host/test_portal_limits.cpp: portal_precedence_limit_beats_stale`, `portal_precedence_entities_unavailable_beats_limit`, `portal_precedence_unknown_when_and_absent_beat_limit`, `portal_on_demand_node_without_any_reading_is_unknown_not_requested_and_quiet`, `portal_not_requested_child_is_left_out_of_a_parents_child_degraded_evidence`, `portal_on_demand_node_derives_normally_after_the_first_reading`, `portal_absent_beats_not_requested` | covered |
| PTL-M6-07 | `tests/host/test_portal_limits.cpp: portal_switch_off_absent_with_action_evidence_and_values_still_emitted`, `portal_switch_off_without_an_action_has_empty_evidence`, `portal_fingerprint_follows_an_absent_when_verdict`; `tests/portal/test_daumen.py::test_switch_off_defaults_absent_to_switched_off_and_keeps_values`, `::test_codegen_limits_are_static_const_and_switch_off_carries_the_action_evidence` | covered |
| PTL-M6-08 | `tests/portal/test_wire_v15.py` (all 13 tests) | covered |
| PTL-M6-09 | compile fixture `tests/components/portal/test.esp32-c6-idf.yaml`; `tests/portal/test_config_full.py::test_compile_fixture_exercises_every_v15_key` | partial. Review only: static RAM before/after. |

### 12.9 Divergences and open questions

D1–D4 are the decided items of §10. D10 (require auth) and D13 (refuse keyed button bodies)
were implemented for [#188](https://github.com/kipp-ing/ESPCars/issues/188), and D14 (URI binding
and nonce replay tracking) for [#187](https://github.com/kipp-ing/ESPCars/issues/187), as approved
2026-12-07 and confirmed 2026-12-08; those divergences and their as-is markers are removed.
Both issues remain bench-pending until `verify.py` and the real HTTP checks pass.
D5–D9 were doc fixes closed by [PR #216](https://github.com/kipp-ing/ESPCars/pull/216) (#189).
Related open issues, referenced and not re-filed:
[#83](https://github.com/kipp-ing/ESPCars/issues/83) (board run v1.5),
[#137](https://github.com/kipp-ing/ESPCars/issues/137) (open ESPHome-review rows),
[#143](https://github.com/kipp-ing/ESPCars/issues/143) (merged review fixes awaiting bench),
[#64](https://github.com/kipp-ing/ESPCars/issues/64) (heap in the runtime path; `ActionBinding::options`
is a `std::vector`, `portal/portal.h:153`).

- **D11 (test text) — resolved.** PS-M1-04 says "only `switch_off` by default (v1.5)"; the test
  that claimed "the portal ships no providers" is now
  `tests/portal/test_registry.py::test_unknown_provider_is_rejected_naming_it`, and
  `::test_shipped_provider_registries_are_exact` asserts the shipped set `{switch_off}`.
  Affects PTL-M1-04.
- **D12 (test strength) — resolved.** `tests/portal/test_asset.py::test_entity_calls_are_not_made_from_the_request_handler`
  scanned only `handleRequest`, `handleBody` and `canHandle`; it now also scans `serve_action_` and
  the other request-side helpers, fails if one is not found, and bans `perform_action_(` and
  `run_actions_(` there. Affects PTL-ACT-3, PTL-M3-09.
