"""portal: one self-describing state tree per device, served as one web page plus a JSON API from
ESPHome's shared `web_server_base`, with optional controls (actions) behind a login.

Contract: docs/portal-spec.md. Wire format `schema_version: 2`, checked by script/portal_schema.py.

The component consumes no bus frames itself; it reads other components' already-decoded entities
(sensor / text_sensor / binary_sensor) and, for actions, drives switch / button / select / number
entities, only from the main loop and only when the YAML declares the action.

Another external component can add data providers at import time with
`register_absent_provider()` and `register_series_provider()`; the portal ships one of its own,
the absent provider `switch_off` (spec 4.6).

Static UI hints (spec 4.9: `lang`, `layout`, value `expert`/limits, action `confirm`/`group`/
`before`, node `borrow`) are written into the page source at codegen (`inject_ui`), so they cost
flash only.
"""

from collections.abc import Callable, Iterable, Iterator, Mapping, Sequence
import gzip
import json
import math
from pathlib import Path
import re
import struct
from typing import Any, NoReturn

import esphome.codegen as cg
from esphome.components import (
    binary_sensor,
    button,
    number,
    select,
    sensor,
    socket,
    switch,
    text_sensor,
    web_server_base,
)
from esphome.components.const import CONF_LABEL, CONF_PROVIDER, CONF_ROLE
from esphome.components.web_server_base import CONF_WEB_SERVER_BASE_ID
import esphome.config_validation as cv
from esphome.const import (
    CONF_ABOVE,
    CONF_ACTION,
    CONF_ACTIONS,
    CONF_AUTH,
    CONF_BELOW,
    CONF_BINARY_SENSOR,
    CONF_BOARD,
    CONF_BUTTON,
    CONF_COUNT,
    CONF_GROUP,
    CONF_ID,
    CONF_KEY,
    CONF_NUMBER,
    CONF_OPTIONS,
    CONF_PASSWORD,
    CONF_PORT,
    CONF_SENSOR,
    CONF_SOURCE,
    CONF_SWITCH,
    CONF_USERNAME,
    CONF_VALUE,
)
from esphome.core import CORE, ID
import esphome.final_validate as fv
from esphome.types import ConfigType

CODEOWNERS = ["@swifty99"]
DEPENDENCIES = ["network"]
DOMAIN = "portal"
AUTO_LOAD = ["web_server_base", "binary_sensor", "sensor", "text_sensor", "socket"]


portal_ns = cg.esphome_ns.namespace("portal")
Portal = portal_ns.class_("Portal", cg.Component)
portal_core_ns = portal_ns.namespace("core")

# The built-in page; `web_asset:` replaces it (spec 4).
BUILTIN_ASSET = Path(__file__).parent / "index.html"

CONF_NODE_ID = "node_id"
CONF_MAC = "mac"
CONF_BUILD = "build"
CONF_OWNS = "owns"
CONF_ROOT_LABEL = "root_label"
CONF_BUDGET_MS = "budget_ms"
CONF_TEXT_MAX = "text_max"
CONF_SUBMODULE_SIZE = "submodule_size"
CONF_WEB_ASSET = "web_asset"
CONF_WEB_ASSET_ID = "web_asset_id"
CONF_TREE = "tree"

CONF_SEGMENT = "segment"
CONF_KIND = "kind"
CONF_CHILDREN = "children"
CONF_VALUES = "values"
CONF_ROLES_AVAILABLE = "roles_available"
CONF_ABSENT = "absent"
CONF_ABSENT_WHEN = "absent_when"
CONF_UNKNOWN_WHEN = "unknown_when"
CONF_TRUST_FROM = "trust_from"
CONF_SERIES = "series"
CONF_INDEX_BASE = "index_base"
CONF_INDEX_FRAME = "index_frame"
CONF_SUBMODULE_POSITION = "submodule_position"
CONF_UNIT = "unit"
CONF_DECIMALS = "decimals"
CONF_TEXT_SENSOR = "text_sensor"
CONF_SELECT = "select"
CONF_CADENCE_MS = "cadence_ms"
CONF_EQUALS = "equals"
CONF_WHY = "why"
# Spec v1.5 (4.3, 4.7, 4.9).
CONF_LANG = "lang"
CONF_LAYOUT = "layout"
CONF_TABS = "tabs"
CONF_GLANCE = "glance"
CONF_NODES = "nodes"
CONF_EXPERT = "expert"
CONF_WARN = "warn"
CONF_BAD = "bad"
CONF_WARN_WHEN = "warn_when"
CONF_BAD_WHEN = "bad_when"
CONF_CONFIRM = "confirm"
CONF_BEFORE = "before"
CONF_ON_DEMAND = "on_demand"
CONF_BORROW = "borrow"

# The page placeholder the UI hints replace (spec 4.9). A page without it is embedded unchanged.
UI_TOKEN = "/*PORTAL_UI*/null"

# Written back during validation so `esphome config` shows the effective result, and so to_code
# reads the very values the tests assert on.
CONF_RESOLVED_PACK_INDEX_BASE = "resolved_pack_index_base"
CONF_RESOLVED_OWNS = "resolved_owns"
CONF_RESOLVED_COMPONENTS = "resolved_components"

# The one frame name the pack-index offset is valid for: never inferred, never defaulted to.
SUBMODULE_CELL_FRAME = "submodule_cell"

_IDENT_RE = re.compile(r"^[a-z][a-z0-9_]*$")
_REF_RE = re.compile(r"^[a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)*/[a-z][a-z0-9_]*$")
_NODE_ID_RE = re.compile(r"^[a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)*$")
_MAC_RE = re.compile(r"^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$")

# Top-level config keys that are infrastructure, not behaviour: never part of served_by.components.
_NON_COMPONENT_TOP_LEVEL_KEYS = frozenset(
    {"substitutions", "packages", "esphome", "external_components"}
)


def _identifier(what: str) -> Callable[[Any], str]:
    def validate(value: Any) -> str:
        value = cv.string_strict(value)
        if not _IDENT_RE.match(value):
            raise cv.Invalid(f"{what} {value!r} must match [a-z][a-z0-9_]*")
        return value

    return validate


_segment = _identifier("segment")
_value_key = _identifier("key")
_why_code = _identifier("why code")


def _role_name(value: Any) -> str:
    value = _identifier("role")(value)
    if len(value.encode("utf-8")) > 39:
        raise cv.Invalid("role must fit in 39 bytes")
    return value


UINT32_MAX = 2**32 - 1
INT32_MAX = 2**31 - 1


def _finite_float32(value: Any) -> float:
    value = cv.float_(value)
    try:
        narrowed = struct.unpack("f", struct.pack("f", value))[0]
    except (OverflowError, struct.error):
        narrowed = math.inf
    if (
        not math.isfinite(narrowed)
        or abs(value) > 3.4028234663852886e38
        or (value != 0 and narrowed == 0)
    ):
        raise cv.Invalid(
            "limit must be finite and fit float32 (maximum magnitude 3.4028234663852886e38; "
            "nonzero values must not round to zero)"
        )
    return value


def _select_option(value: str) -> str:
    if "\0" in value:
        raise cv.Invalid("select option must not contain NUL")
    if len(value.encode("utf-8")) >= 64:
        raise cv.Invalid("select option must fit in 63 bytes (UTF-8)")
    return value


# These why-codes derive their meaning from evidence (counters, response codes) that a
# config-declared why cannot carry, so they are unrepresentable in `unknown_when.why`, and in
# `absent` unless the chosen `absent_when` provider declares evidence for exactly that code.
_EVIDENCE_GATED_WHY_CODES = frozenset(
    {"never_announced", "no_transfer", "crc_fail", "negative_response"}
)


def _config_why_code(value: Any) -> str:
    """Backs `unknown_when.why`: unconditionally refuses the evidence-gated codes."""
    value = _why_code(value)
    if value in _EVIDENCE_GATED_WHY_CODES:
        raise cv.Invalid(
            f"why code {value!r} is evidence-gated: its verdict is drawn from evidence this "
            "component has no mechanism to attach to a config-declared why, so declaring it here "
            "would put an evidence-free claim on the wire. 'absent' with an 'absent_when' "
            "provider that declares matching evidence is the one place it is legal."
        )
    return value


# ---------------------------------------------------------------------------------------------
# Provider registry (spec 4.6). The portal ships none; another external component calls the two
# register functions at import time.
#   ABSENT_PROVIDERS[name]  = {args, source_type, cast, body, evidence, for_why}
#   SERIES_PROVIDERS[name]  = {args, source_type, cast, body}
# `body` is C++ text, `str.format`-ed with the provider's resolved args; it sees `source`, the
# `source` object as a `cast *`. An absent body returns bool (true -> absent). A series body
# returns bool and fills `out` for the zero-based `index` (SeriesElement: cls, has_value, value).
ABSENT_PROVIDERS: dict = {}
SERIES_PROVIDERS: dict = {}


def register_absent_provider(
    name: str,
    *,
    args: Mapping[str, Callable[[Any], Any]],
    source_type: cg.MockObjClass,
    body: str,
    evidence: str | None = None,
    for_why: Iterable[str] = (),
    default_why: str | None = None,
) -> None:
    """`default_why`: the why-code a node gets when it declares `absent_when` with this provider
    but no `absent:` of its own (spec 4.1)."""
    ABSENT_PROVIDERS[name] = {
        "args": dict(args),
        "source_type": source_type,
        "cast": str(source_type),
        "body": body,
        "evidence": evidence,
        "for_why": tuple(for_why),
        "default_why": default_why,
    }


def register_series_provider(
    name: str,
    *,
    args: Mapping[str, Callable[[Any], Any]],
    source_type: cg.MockObjClass,
    body: str,
) -> None:
    SERIES_PROVIDERS[name] = {
        "args": dict(args),
        "source_type": source_type,
        "cast": str(source_type),
        "body": body,
    }


def _registered(registry: Mapping[str, dict[str, Any]]) -> list[str] | str:
    names = sorted(registry)
    return names or "none registered"


def _provider_backs_why(entry: dict[str, Any], code: str) -> bool:
    """`for_why` alone is not enough: a provider naming a code but carrying no `evidence`
    fragment would ship the wire-invalid `"evidence":{}`. Both must be present together."""
    return bool(entry.get("evidence")) and code in entry.get("for_why", ())


def _validate_absent_evidence(value: ConfigType) -> ConfigType:
    code = value.get(CONF_ABSENT)
    if code is None or code not in _EVIDENCE_GATED_WHY_CODES:
        return value
    absent_when = value.get(CONF_ABSENT_WHEN)
    provider = absent_when[CONF_PROVIDER] if absent_when else None
    spec = ABSENT_PROVIDERS.get(provider) if provider else None
    if spec is None or not _provider_backs_why(spec, code):
        permitted = sorted(
            n for n, e in ABSENT_PROVIDERS.items() if _provider_backs_why(e, code)
        )
        raise cv.Invalid(
            f"why code {code!r} is evidence-gated: its verdict needs evidence this component has "
            "no mechanism to attach to a config-declared why on its own. 'absent_when' opens it "
            f"only for a provider that declares matching evidence (permitted here: "
            f"{permitted or 'none'}); declare one, or use a different code."
        )
    return value


def _check_provider_args(
    what: str, provider: str, spec: dict[str, Any], present_args: set[str]
) -> None:
    declared = set(spec["args"])
    missing = declared - present_args
    if missing:
        raise cv.Invalid(f"{what}.provider {provider!r} requires {sorted(missing)}")
    extra = present_args - declared
    if extra:
        raise cv.Invalid(
            f"{what}.provider {provider!r} does not accept {sorted(extra)}"
        )


def _validated_args(what: str, spec: dict[str, Any], value: ConfigType) -> ConfigType:
    out = {}
    for arg_key, validator in spec["args"].items():
        try:
            out[arg_key] = validator(value[arg_key])
        except cv.Invalid as err:
            raise cv.Invalid(f"{what}.{arg_key}: {err}") from err
    return out


def _absent_when_schema(value: ConfigType) -> ConfigType:
    if not isinstance(value, dict):
        raise cv.Invalid("absent_when must be a mapping")
    if CONF_PROVIDER not in value:
        raise cv.Invalid("absent_when requires 'provider'")
    provider = value[CONF_PROVIDER]
    if provider not in ABSENT_PROVIDERS:
        raise cv.Invalid(
            f"absent_when.provider {provider!r} is not one of {_registered(ABSENT_PROVIDERS)}"
        )
    if CONF_SOURCE not in value:
        raise cv.Invalid("absent_when requires 'source'")
    spec = ABSENT_PROVIDERS[provider]
    _check_provider_args(
        "absent_when", provider, spec, set(value) - {CONF_SOURCE, CONF_PROVIDER}
    )
    out = dict(value)
    out[CONF_SOURCE] = cv.use_id(spec["source_type"])(value[CONF_SOURCE])
    out.update(_validated_args("absent_when", spec, value))
    return out


def _nonempty_string(value: Any) -> str:
    value = cv.string_strict(value)
    if value == "":
        raise cv.Invalid("must not be empty")
    return value


def _port(value: Any) -> int:
    value = cv.port(value)
    if value in (32767, 65535):
        raise cv.Invalid(f"port {value} is forbidden: it wedges httpd_stop() and OTA")
    return value


def _mac(value: Any) -> str:
    value = cv.string_strict(value)
    if not _MAC_RE.match(value):
        raise cv.Invalid(f"mac {value!r} must be 6 colon-separated hex octets")
    return value.upper()


def _node_id(value: Any) -> str:
    if isinstance(value, bool):
        raise cv.Invalid("node_id must be an int or a string")
    if isinstance(value, int):
        return f"0x{value:X}"
    if isinstance(value, str):
        try:
            parsed = int(value, 0)
        except ValueError as err:
            raise cv.Invalid(f"node_id {value!r} is not a valid integer") from err
        return f"0x{parsed:X}"
    raise cv.Invalid("node_id must be an int or a string")


def _budget_ms(value: Any) -> int | None:
    """A node budget: a positive number of milliseconds, or an explicit null.

    Explicit null is distinct from omitting the key (omitted -> derived from `cadence_ms`). Every
    null spelling is accepted: `budget_ms:`, `budget_ms: null` and `budget_ms: ~` all reach a
    validator as Python None, while `cv.none` accepts only the strings "none"/"None".
    """
    if value is None or value in ("none", "None"):
        return None
    return cv.int_range(min=1, max=UINT32_MAX)(value)


def _component_level_budget_removed(value: Any) -> NoReturn:
    raise cv.Invalid(
        "budget_ms is a per-node key, not a component-level one: put it on a 'tree' node, or "
        "omit it and declare 'cadence_ms' on that node's values so the budget is derived. A "
        "component-level default would be the fallback number a node with unjudgeable "
        "freshness must never serve."
    )


def _unique_segments(nodes: list[ConfigType]) -> list[ConfigType]:
    seen = set()
    for node in nodes:
        segment = node[CONF_SEGMENT]
        if segment in seen:
            raise cv.Invalid(f"duplicate segment {segment!r} among siblings")
        seen.add(segment)
    return nodes


def _limit_bound(value: ConfigType) -> ConfigType:
    """`{below: x, above: y}`, at least one (spec 4.3)."""
    value = cv.Schema(
        {
            cv.Optional(CONF_BELOW): _finite_float32,
            cv.Optional(CONF_ABOVE): _finite_float32,
        }
    )(value)
    if not value:
        raise cv.Invalid("a limit needs at least one of 'below' or 'above'")
    return value


VALUE_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_KEY): _value_key,
        cv.Required(CONF_LABEL): _nonempty_string,
        cv.Optional(CONF_UNIT): cv.string_strict,
        cv.Optional(CONF_DECIMALS, default=0): cv.int_range(min=0, max=6),
        cv.Optional(CONF_CADENCE_MS): cv.int_range(min=1, max=UINT32_MAX),
        cv.Optional(CONF_EXPERT, default=False): cv.boolean,
        cv.Optional(CONF_WARN): _limit_bound,
        cv.Optional(CONF_BAD): _limit_bound,
        cv.Optional(CONF_WARN_WHEN): cv.boolean,
        cv.Optional(CONF_BAD_WHEN): cv.boolean,
        cv.Exclusive(CONF_SENSOR, "entity"): cv.use_id(sensor.Sensor),
        cv.Exclusive(CONF_TEXT_SENSOR, "entity"): cv.use_id(text_sensor.TextSensor),
        cv.Exclusive(CONF_BINARY_SENSOR, "entity"): cv.use_id(
            binary_sensor.BinarySensor
        ),
    }
)

_ENTITY_KEYS = (CONF_SENSOR, CONF_TEXT_SENSOR, CONF_BINARY_SENSOR)


def _require_one_entity(value: ConfigType) -> ConfigType:
    present = [key for key in _ENTITY_KEYS if key in value]
    if len(present) != 1:
        raise cv.Invalid(
            "a value needs exactly one of 'sensor', 'text_sensor' or 'binary_sensor'"
        )
    return value


def _no_cadence_on_binary_sensor(value: ConfigType) -> ConfigType:
    """ESPHome fires no state callback when a boolean republishes an unchanged value, so a
    `cadence_ms` on a binary_sensor value would be a number the portal cannot observe."""
    if CONF_BINARY_SENSOR in value and CONF_CADENCE_MS in value:
        raise cv.Invalid(
            "a value bound to 'binary_sensor' may not declare 'cadence_ms': a cadence this "
            "component cannot observe (no callback fires on an unchanged boolean republish) is "
            "an invented number"
        )
    return value


def _limits_fit_entity(value: ConfigType) -> ConfigType:
    """Spec 4.3: numeric limits on `sensor` values, `*_when` on `binary_sensor` values, none on text."""
    numeric = [k for k in (CONF_WARN, CONF_BAD) if k in value]
    boolean = [k for k in (CONF_WARN_WHEN, CONF_BAD_WHEN) if k in value]
    if CONF_TEXT_SENSOR in value and (numeric or boolean):
        raise cv.Invalid(
            f"a 'text_sensor' value carries no limits ({numeric + boolean})"
        )
    if CONF_BINARY_SENSOR in value and numeric:
        raise cv.Invalid(
            f"{numeric} are numeric limits; a 'binary_sensor' value uses 'warn_when'/'bad_when'"
        )
    if CONF_SENSOR in value and boolean:
        raise cv.Invalid(
            f"{boolean} are boolean limits; a 'sensor' value uses 'warn'/'bad' with below/above"
        )
    return value


VALUE_SCHEMA = cv.All(
    VALUE_SCHEMA, _require_one_entity, _no_cadence_on_binary_sensor, _limits_fit_entity
)

_index_frame_name = _identifier("index_frame")


def _index_frame(value: Any) -> str | None:
    """Required-but-nullable: a producer that cannot name the frame must STATE that explicitly.
    Every YAML null spelling resolves to Python None before this runs, so None always means "the
    config said null"; omission is rejected by `cv.Required`."""
    if value is None:
        return None
    return _index_frame_name(value)


_SERIES_BASE_KEYS = frozenset(
    {
        CONF_KEY,
        CONF_LABEL,
        CONF_UNIT,
        CONF_INDEX_BASE,
        CONF_INDEX_FRAME,
        CONF_COUNT,
        CONF_DECIMALS,
    }
    | {CONF_SOURCE, CONF_PROVIDER}
)


def _validate_series_provider(value: ConfigType) -> ConfigType:
    value = dict(value)
    has_source = CONF_SOURCE in value
    has_provider = CONF_PROVIDER in value
    if has_provider and not has_source:
        raise cv.Invalid("series.provider requires series.source")
    if has_source and not has_provider:
        raise cv.Invalid("series.source requires series.provider")

    present_args = {key for key in value if key not in _SERIES_BASE_KEYS}
    if not has_provider:
        if present_args:
            raise cv.Invalid(
                f"series {sorted(present_args)} may only be given alongside 'provider'"
            )
        return value

    provider = value[CONF_PROVIDER]
    if provider not in SERIES_PROVIDERS:
        raise cv.Invalid(
            f"series.provider {provider!r} is not one of {_registered(SERIES_PROVIDERS)}"
        )
    spec = SERIES_PROVIDERS[provider]
    _check_provider_args("series", provider, spec, present_args)
    value[CONF_SOURCE] = cv.use_id(spec["source_type"])(value[CONF_SOURCE])
    value.update(_validated_args("series", spec, value))
    return value


SERIES_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.Required(CONF_KEY): _value_key,
            cv.Required(CONF_LABEL): _nonempty_string,
            cv.Optional(CONF_UNIT): cv.string_strict,
            cv.Required(CONF_INDEX_BASE): cv.int_range(min=0, max=INT32_MAX),
            cv.Required(CONF_INDEX_FRAME): _index_frame,
            cv.Required(CONF_COUNT): cv.int_range(min=1, max=64),
            cv.Optional(CONF_DECIMALS, default=0): cv.int_range(min=0, max=6),
            cv.Optional(CONF_SOURCE): cv.string_strict,
            cv.Optional(CONF_PROVIDER): cv.string_strict,
        },
        extra=cv.ALLOW_EXTRA,  # provider arguments: checked against the chosen provider
    ),
    _validate_series_provider,
)

UNKNOWN_WHEN_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_VALUE): _value_key,
        cv.Required(CONF_EQUALS): cv.string_strict,
        cv.Required(CONF_WHY): _config_why_code,
    }
)

_ACTION_CONTROL_KEYS = (CONF_SWITCH, CONF_BUTTON, CONF_SELECT, CONF_NUMBER)


def _ref(what: str) -> Callable[[Any], str]:
    def validate(value: Any) -> str:
        value = cv.string_strict(value)
        if not _REF_RE.match(value):
            raise cv.Invalid(
                f"{what} {value!r} must be '<node id>/<key>' (e.g. 'bus.unit/rate')"
            )
        return value

    return validate


def _node_id_ref(value: Any) -> str:
    value = cv.string_strict(value)
    if not _NODE_ID_RE.match(value):
        raise cv.Invalid(f"node id {value!r} must be a dotted id (e.g. 'bus.unit')")
    return value


# `value` is typed against the target control once the whole tree is known (_check_ui_refs).
BEFORE_SCHEMA = cv.Schema(
    {cv.Required(CONF_ACTION): _ref("action ref"), cv.Required(CONF_VALUE): cv.valid}
)
BORROW_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_ACTION): _ref("action ref"),
        cv.Optional(CONF_BEFORE): cv.All(
            cv.ensure_list(BEFORE_SCHEMA), cv.Length(min=1)
        ),
    }
)
DEFAULT_ACTION_DECIMALS = 2


def _validate_action(value: ConfigType) -> ConfigType:
    present = [key for key in _ACTION_CONTROL_KEYS if key in value]
    if len(present) != 1:
        raise cv.Invalid(
            "an action needs exactly one of 'switch', 'button', 'select' or 'number'"
        )
    value = dict(value)
    if CONF_DECIMALS in value and present[0] != CONF_NUMBER:
        raise cv.Invalid("'decimals' is only valid on a 'number' action")
    if present[0] == CONF_NUMBER:
        value.setdefault(CONF_DECIMALS, DEFAULT_ACTION_DECIMALS)
    return value


ACTION_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.Required(CONF_KEY): _value_key,
            cv.Required(CONF_LABEL): _nonempty_string,
            cv.Optional(CONF_SWITCH): cv.use_id(switch.Switch),
            cv.Optional(CONF_BUTTON): cv.use_id(button.Button),
            cv.Optional(CONF_SELECT): cv.use_id(select.Select),
            cv.Optional(CONF_NUMBER): cv.use_id(number.Number),
            cv.Optional(CONF_DECIMALS): cv.int_range(min=0, max=6),
            cv.Optional(CONF_CONFIRM): cv.one_of("hold", lower=True),
            cv.Optional(CONF_GROUP): _nonempty_string,
            cv.Optional(CONF_BEFORE): cv.All(
                cv.ensure_list(BEFORE_SCHEMA), cv.Length(min=1)
            ),
        }
    ),
    _validate_action,
)


def _node_schema(value: ConfigType) -> ConfigType:
    return NODE_SCHEMA(value)


def _validate_node_cross_fields(value: ConfigType) -> ConfigType:
    if CONF_ABSENT_WHEN in value and CONF_ABSENT not in value:
        default_why = ABSENT_PROVIDERS[value[CONF_ABSENT_WHEN][CONF_PROVIDER]].get(
            "default_why"
        )
        if default_why is None:
            raise cv.Invalid("'absent_when' requires 'absent' on the same node")
        value[CONF_ABSENT] = default_why

    if value.get(CONF_ON_DEMAND) and CONF_VALUES not in value:
        raise cv.Invalid(
            "'on_demand: true' needs 'values': the node is 'not_requested' until one of its own "
            "values has a reading, so without values it would be for ever"
        )

    if CONF_ABSENT in value:
        if CONF_ABSENT_WHEN in value:
            # A conditionally-absent node is a real node: values/children/series/actions stay.
            exclusive_with_absent = [
                key for key in (CONF_ROLE, CONF_UNKNOWN_WHEN) if key in value
            ]
        else:
            exclusive_with_absent = [
                key
                for key in (
                    CONF_VALUES,
                    CONF_CHILDREN,
                    CONF_ROLE,
                    CONF_UNKNOWN_WHEN,
                    CONF_SERIES,
                    CONF_ACTIONS,
                )
                if key in value
            ]
        if exclusive_with_absent:
            raise cv.Invalid(
                f"'absent' is mutually exclusive with {exclusive_with_absent}"
            )
        _validate_absent_evidence(value)

    if CONF_ROLE in value:
        roles_available = value.get(CONF_ROLES_AVAILABLE)
        if not roles_available:
            raise cv.Invalid("'role' requires a non-empty 'roles_available' list")
        if value[CONF_ROLE] not in roles_available:
            raise cv.Invalid(
                f"role {value[CONF_ROLE]!r} is not in roles_available {roles_available!r}"
            )

    own_keys = set()
    for entry in value.get(CONF_VALUES, []):
        key = entry[CONF_KEY]
        if key in own_keys:
            raise cv.Invalid(
                f"duplicate value key {key!r} on node {value[CONF_SEGMENT]!r}"
            )
        own_keys.add(key)
    text_keys = {
        v[CONF_KEY] for v in value.get(CONF_VALUES, []) if CONF_TEXT_SENSOR in v
    }

    if CONF_SERIES in value and value[CONF_SERIES][CONF_KEY] in own_keys:
        raise cv.Invalid(
            f"series key {value[CONF_SERIES][CONF_KEY]!r} collides with one of this node's "
            "own value keys -- a node's own values and its series share one key namespace"
        )

    action_keys = [a[CONF_KEY] for a in value.get(CONF_ACTIONS, [])]
    for key in action_keys:
        if action_keys.count(key) > 1:
            raise cv.Invalid(f"duplicate action key {key!r} on one node")

    if CONF_UNKNOWN_WHEN in value:
        if CONF_CHILDREN in value:
            raise cv.Invalid("'unknown_when' cannot be combined with 'children'")
        target = value[CONF_UNKNOWN_WHEN][CONF_VALUE]
        if target not in own_keys:
            raise cv.Invalid(
                f"unknown_when.value {target!r} is not one of this node's own values"
            )
        if target not in text_keys:
            raise cv.Invalid(
                f"unknown_when.value {target!r} must reference a value bound to a text_sensor"
            )

    if CONF_TRUST_FROM in value:
        target = value[CONF_TRUST_FROM]
        if target not in own_keys:
            raise cv.Invalid(
                f"trust_from {target!r} is not one of this node's own values"
            )
        if target not in text_keys:
            raise cv.Invalid(
                f"trust_from {target!r} must reference a value bound to a text_sensor"
            )

    # A node carrying a binary_sensor value may not declare a positive budget_ms: a boolean's age
    # is since its last CHANGE, so a finite budget would let a healthy, still-reconfirming boolean
    # tip 'stale'. `budget_ms: null` stays legal.
    if value.get(CONF_BUDGET_MS) is not None and any(
        CONF_BINARY_SENSOR in v for v in value.get(CONF_VALUES, [])
    ):
        raise cv.Invalid(
            "a node carrying a 'binary_sensor' value may not declare an explicit positive "
            "'budget_ms': a boolean's age is since its last CHANGE, not its last publish (no "
            "callback fires on an unchanged republish), so a finite budget would let a "
            "healthy, still-reconfirming boolean tip 'stale'. Omit budget_ms, or declare it "
            "explicitly null"
        )

    return value


def _apply_derived_budget(value: ConfigType) -> ConfigType:
    """Resolves every node's effective `budget_ms` at schema time and writes it back, so
    `esphome config` shows it. An explicit `budget_ms:` (any null spelling normalised to None)
    wins; otherwise no own values, or any own value without `cadence_ms`, means None; else 3x the
    slowest cadence."""
    value = dict(value)
    if CONF_BUDGET_MS in value:
        return value
    values = value.get(CONF_VALUES, [])
    if not values:
        value[CONF_BUDGET_MS] = None
        return value
    cadences = [v.get(CONF_CADENCE_MS) for v in values]
    value[CONF_BUDGET_MS] = (
        None if any(c is None for c in cadences) else _budget_ms(3 * max(cadences))
    )
    return value


NODE_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.Required(CONF_SEGMENT): _segment,
            cv.Required(CONF_KIND): _nonempty_string,
            cv.Required(CONF_LABEL): _nonempty_string,
            cv.Optional(CONF_BUDGET_MS): _budget_ms,
            cv.Optional(CONF_CHILDREN): cv.All(
                cv.ensure_list(_node_schema), cv.Length(min=1), _unique_segments
            ),
            cv.Optional(CONF_VALUES): cv.All(
                cv.ensure_list(VALUE_SCHEMA), cv.Length(min=1)
            ),
            cv.Optional(CONF_ACTIONS): cv.All(
                cv.ensure_list(ACTION_SCHEMA), cv.Length(min=1)
            ),
            cv.Optional(CONF_ROLE): _role_name,
            cv.Optional(CONF_ROLES_AVAILABLE): cv.All(
                cv.ensure_list(_role_name), cv.Length(min=1)
            ),
            cv.Optional(CONF_ABSENT): _why_code,
            cv.Optional(CONF_ABSENT_WHEN): _absent_when_schema,
            cv.Optional(CONF_UNKNOWN_WHEN): UNKNOWN_WHEN_SCHEMA,
            cv.Optional(CONF_TRUST_FROM): _value_key,
            cv.Optional(CONF_SERIES): SERIES_SCHEMA,
            cv.Optional(CONF_SUBMODULE_POSITION): cv.int_range(min=1),
            cv.Optional(CONF_ON_DEMAND, default=False): cv.boolean,
            cv.Optional(CONF_BORROW): cv.All(
                cv.ensure_list(BORROW_SCHEMA), cv.Length(min=1)
            ),
        }
    ),
    _validate_node_cross_fields,
    _apply_derived_budget,
)

# `auth:` is required as soon as any action is configured (#188, enforced in _check_tree
# below); without actions it is optional. It guards the POST actions only; viewing (the page and
# /api/v1/state) is always open.
AUTH_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_USERNAME): _nonempty_string,
        cv.Required(CONF_PASSWORD): _nonempty_string,
    }
)


def _web_asset(value: Any) -> str:
    """`web_asset:` replaces the built-in page. Relative paths resolve against the YAML."""
    value = cv.string_strict(value)
    path = Path(value)
    if not path.is_absolute():
        try:
            path = CORE.relative_config_path(value)
        except (TypeError, AttributeError):  # no YAML context (direct schema call)
            path = Path(value)
    path = Path(path)
    if not path.is_file():
        raise cv.Invalid(f"web_asset file {str(path)!r} does not exist")
    return str(path)


def _iter_tree(
    nodes: list[ConfigType], prefix: str
) -> Iterator[tuple[str, ConfigType]]:
    """Depth-first (dotted_id, node_config) pairs. `tree:` is the synthetic root's children, so a
    top-level node's id is its bare segment; every level below prefixes with its parent."""
    for node in nodes:
        node_id = node[CONF_SEGMENT] if not prefix else f"{prefix}.{node[CONF_SEGMENT]}"
        yield node_id, node
        yield from _iter_tree(node.get(CONF_CHILDREN, []), node_id)


def _iter_tree_with_parent(
    nodes: list[ConfigType], prefix: str, parent_id: str | None
) -> Iterator[tuple[str, ConfigType, str | None]]:
    for node in nodes:
        node_id = node[CONF_SEGMENT] if not prefix else f"{prefix}.{node[CONF_SEGMENT]}"
        yield node_id, node, parent_id
        yield from _iter_tree_with_parent(node.get(CONF_CHILDREN, []), node_id, node_id)


def _resolve_submodule_positions(config: ConfigType) -> None:
    """Written back onto each series config as `resolved_pack_index_base` (needs the whole tree).

    1. No two nodes may declare the same `submodule_position`, and a position needs the
       top-level `submodule_size`.
    2. Every node carrying a `series` resolves `pack_index_base` from the NEAREST ancestor at or
       above itself that declares a position. None -> null. Found: `index_frame` decides:
       `submodule_cell` -> (position - 1) * submodule_size + index_base; explicit null -> error
       (an unnamed frame never gets an offset); any other named frame -> null."""
    all_nodes = list(_iter_tree_with_parent(config[CONF_TREE], "", None))
    by_id = {node_id: node for node_id, node, _ in all_nodes}
    parent_of = {node_id: parent_id for node_id, _, parent_id in all_nodes}

    positions_seen: dict[int, str] = {}
    for node_id, node, _ in all_nodes:
        if CONF_SUBMODULE_POSITION not in node:
            continue
        position = node[CONF_SUBMODULE_POSITION]
        if position in positions_seen:
            raise cv.Invalid(
                f"submodule_position {position} is declared by both {positions_seen[position]!r} "
                f"and {node_id!r}: a submodule's position is declared once"
            )
        positions_seen[position] = node_id
        if CONF_SUBMODULE_SIZE not in config:
            raise cv.Invalid(
                f"node {node_id!r} declares submodule_position but the top-level 'submodule_size' is not set"
            )

    for node_id, node, _ in all_nodes:
        if CONF_SERIES not in node:
            continue
        walk = node_id
        position = None
        position_node_id = None
        while walk is not None:
            candidate = by_id[walk]
            if CONF_SUBMODULE_POSITION in candidate:
                position = candidate[CONF_SUBMODULE_POSITION]
                position_node_id = walk
                break
            walk = parent_of.get(walk)
        series = node[CONF_SERIES]
        if position is None:
            series[CONF_RESOLVED_PACK_INDEX_BASE] = None
            continue
        index_frame = series.get(CONF_INDEX_FRAME)
        if index_frame is None:
            raise cv.Invalid(
                f"series {series.get(CONF_KEY)!r} on node {node_id!r} states index_frame: null, but "
                f"{position_node_id!r} declares submodule_position {position}: deriving "
                "pack_index_base would add a submodule-sized offset to indices whose frame this "
                f"producer declined to name. State index_frame: {SUBMODULE_CELL_FRAME} if these "
                "indices do count submodule cells, or keep the series out from under a declared "
                "submodule_position; the frame is never recovered from kind, key, label or unit."
            )
        if index_frame == SUBMODULE_CELL_FRAME:
            base = (position - 1) * config[CONF_SUBMODULE_SIZE] + series[
                CONF_INDEX_BASE
            ]
            if base > INT32_MAX:
                raise cv.Invalid(
                    f"node {node_id!r}: derived pack_index_base must be at most {INT32_MAX}"
                )
            series[CONF_RESOLVED_PACK_INDEX_BASE] = base
        else:
            series[CONF_RESOLVED_PACK_INDEX_BASE] = None


def _validate_owns(config: ConfigType) -> None:
    """Spec 4.2: `owns` is YAML, never derived from which components are compiled."""
    owns = list(config.get(CONF_OWNS, []))
    all_ids = {node_id for node_id, _ in _iter_tree(config[CONF_TREE], "")}
    seen = set()
    for owned in owns:
        if owned not in all_ids:
            raise cv.Invalid(f"owns entry {owned!r} names no node in 'tree'")
        if owned in seen:
            raise cv.Invalid(f"owns entry {owned!r} is listed twice")
        seen.add(owned)
    identity_complete = (
        CONF_BOARD in config and CONF_NODE_ID in config and CONF_MAC in config
    )
    if identity_complete and not owns:
        raise cv.Invalid(
            "board/node_id/mac are all set, so served_by.state would be 'ok', but 'owns' is empty: "
            "an identity that serves state 'ok' must own something. List the node ids this device "
            "owns under 'owns:', or drop part of the identity."
        )
    config[CONF_RESOLVED_OWNS] = owns


def _tree_refs(
    config: ConfigType,
) -> tuple[list[str], dict[str, ConfigType], dict[str, tuple[str, ConfigType]]]:
    """(node ids, value refs -> value conf, action refs -> (control, action conf)), refs as
    `<node id>/<key>` (spec 4.9)."""
    node_ids, value_refs, action_refs = [], {}, {}
    for node_id, node in _iter_tree(config[CONF_TREE], ""):
        node_ids.append(node_id)
        for value_conf in node.get(CONF_VALUES, []):
            value_refs[f"{node_id}/{value_conf[CONF_KEY]}"] = value_conf
        for action_conf in node.get(CONF_ACTIONS, []):
            control = next(k for k in _ACTION_CONTROL_KEYS if k in action_conf)
            action_refs[f"{node_id}/{action_conf[CONF_KEY]}"] = (control, action_conf)
    return node_ids, value_refs, action_refs


def _unknown_ref(what: str, ref: str, valid: Iterable[str]) -> cv.Invalid:
    return cv.Invalid(
        f"{what} {ref!r} names nothing in 'tree'; valid: {sorted(valid) or 'none'}"
    )


_BEFORE_VALUE = {
    CONF_SELECT: cv.string,
    CONF_NUMBER: cv.float_,
    CONF_SWITCH: cv.boolean,
}


def _check_before(
    where: str,
    entries: list[ConfigType],
    action_refs: dict[str, tuple[str, ConfigType]],
    own_ref: str | None = None,
) -> None:
    """Spec 4.7: each `before` entry names a select/number/switch action (not the action itself)
    and carries a value of that control's type; written back typed."""
    settable = {
        ref for ref, (control, _) in action_refs.items() if control in _BEFORE_VALUE
    }
    for entry in entries:
        ref = entry[CONF_ACTION]
        if ref not in action_refs:
            raise _unknown_ref(f"{where}: before.action", ref, settable)
        control, _ = action_refs[ref]
        if control not in _BEFORE_VALUE:
            raise cv.Invalid(
                f"{where}: before.action {ref!r} is a {control}; 'before' can only set a select, number or "
                f"switch (valid: {sorted(settable) or 'none'})"
            )
        if ref == own_ref:
            raise cv.Invalid(f"{where}: before.action {ref!r} is the action itself")
        if isinstance(entry[CONF_VALUE], bool) and control != CONF_SWITCH:
            raise cv.Invalid(
                f"{where}: before {ref!r} is a {control}; a bool value fits only a switch"
            )
        try:
            entry[CONF_VALUE] = _BEFORE_VALUE[control](entry[CONF_VALUE])
        except cv.Invalid as err:
            raise cv.Invalid(f"{where}: before {ref!r} is a {control}: {err}") from err


def _check_ui_refs(config: ConfigType) -> None:
    """Spec 4.9: every ref in `layout`, `before` and `borrow` names something in the tree."""
    node_ids, value_refs, action_refs = _tree_refs(config)
    tabs = config.get(CONF_LAYOUT, {}).get(CONF_TABS, [])
    for i, tab in enumerate(tabs):
        for ref in tab.get(CONF_GLANCE, []):
            if ref not in value_refs:
                raise _unknown_ref(f"layout.tabs[{i}].glance", ref, value_refs)
        for node_id in tab.get(CONF_NODES, []):
            if node_id not in node_ids:
                raise _unknown_ref(f"layout.tabs[{i}].nodes", node_id, node_ids)
    for node_id, node in _iter_tree(config[CONF_TREE], ""):
        for action_conf in node.get(CONF_ACTIONS, []):
            own = f"{node_id}/{action_conf[CONF_KEY]}"
            if CONF_BEFORE in action_conf:
                _check_before(
                    f"action {own!r}", action_conf[CONF_BEFORE], action_refs, own
                )
        for entry in node.get(CONF_BORROW, []):
            if entry[CONF_ACTION] not in action_refs:
                raise _unknown_ref(
                    f"node {node_id!r}: borrow.action", entry[CONF_ACTION], action_refs
                )
            if CONF_BEFORE in entry:
                _check_before(
                    f"node {node_id!r} borrow {entry[CONF_ACTION]!r}",
                    entry[CONF_BEFORE],
                    action_refs,
                )


def _entity_config(
    full: ConfigType, domain: str, entity_id: ID | str
) -> ConfigType | None:
    for item in full.get(domain, []) or []:
        if (
            isinstance(item, dict)
            and CONF_ID in item
            and str(item[CONF_ID]) == str(entity_id)
        ):
            return item
    return None


def _check_before_against_entities(config: ConfigType, full: ConfigType) -> None:
    """Spec 4.7: where the target entity's config is known (a select's `options`, a number's
    `min_value`/`max_value`), the `before` value must fit it."""
    _, _, action_refs = _tree_refs(config)
    entries = []
    for node_id, node in _iter_tree(config[CONF_TREE], ""):
        for action_conf in node.get(CONF_ACTIONS, []):
            entries += [
                (f"action '{node_id}/{action_conf[CONF_KEY]}'", e)
                for e in action_conf.get(CONF_BEFORE, [])
            ]
        for b in node.get(CONF_BORROW, []):
            entries += [
                (f"node {node_id!r} borrow {b[CONF_ACTION]!r}", e)
                for e in b.get(CONF_BEFORE, [])
            ]
    for where, entry in entries:
        control, action_conf = action_refs[entry[CONF_ACTION]]
        target = _entity_config(full, control, action_conf[control])
        if target is None:
            continue
        value = entry[CONF_VALUE]
        options = target.get("options")
        if (
            control == CONF_SELECT
            and isinstance(options, list)
            and value not in [str(o) for o in options]
        ):
            raise cv.Invalid(
                f"{where}: before {entry[CONF_ACTION]!r} value {value!r} is not an option of "
                f"{action_conf[control]} ({[str(o) for o in options]})"
            )
        if control == CONF_NUMBER:
            low, high = target.get("min_value"), target.get("max_value")
            if (isinstance(low, (int, float)) and value < low) or (
                isinstance(high, (int, float)) and value > high
            ):
                raise cv.Invalid(
                    f"{where}: before {entry[CONF_ACTION]!r} value {value} is outside "
                    f"[{low}, {high}] of {action_conf[control]}"
                )


def _check_tree(config: ConfigType) -> ConfigType:
    """Rules that need the whole tree. Run at schema time (also reachable without the loader) and
    again in the final validation; both are idempotent."""
    nodes = list(_iter_tree(config[CONF_TREE], ""))
    seen = {"car"}
    for node_id, _ in nodes:
        if node_id in seen:
            raise cv.Invalid(f"node id {node_id!r} is reserved or duplicated")
        seen.add(node_id)
    if CONF_AUTH not in config and any(node.get(CONF_ACTIONS) for _, node in nodes):
        raise cv.Invalid(
            "portal: actions require authentication; add 'auth:' with nonempty 'username:' "
            "and 'password:' under 'portal:', or remove all 'actions:' entries"
        )
    _validate_owns(config)
    _resolve_submodule_positions(config)
    _check_ui_refs(config)
    return config


TAB_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_LABEL): _nonempty_string,
        cv.Optional(CONF_GLANCE, default=[]): cv.All(
            cv.ensure_list(_ref("glance ref")), cv.Length(max=4)
        ),
        cv.Optional(CONF_NODES, default=[]): cv.ensure_list(_node_id_ref),
    }
)
LAYOUT_SCHEMA = cv.Schema(
    {
        cv.Optional(CONF_TABS, default=[]): cv.All(
            cv.ensure_list(TAB_SCHEMA), cv.Length(max=5)
        )
    }
)


def _consume_sockets(config: ConfigType) -> ConfigType:
    # The listening socket belongs to web_server_base.
    socket.consume_sockets(3, "portal")(config)
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(Portal),
            cv.GenerateID(CONF_WEB_SERVER_BASE_ID): cv.use_id(
                web_server_base.WebServerBase
            ),
            cv.GenerateID(CONF_WEB_ASSET_ID): cv.declare_id(cg.uint8),
            cv.Optional(CONF_PORT, default=80): _port,
            cv.Optional(CONF_BOARD): cv.string_strict,
            cv.Optional(CONF_NODE_ID): _node_id,
            cv.Optional(CONF_MAC): _mac,
            cv.Required(CONF_BUILD): cv.string_strict,
            cv.Optional(CONF_OWNS): cv.ensure_list(cv.string_strict),
            cv.Optional(CONF_ROOT_LABEL, default="Vehicle"): _nonempty_string,
            # Removed in favour of per-node budgets, kept as an explaining refusal.
            cv.Optional(CONF_BUDGET_MS): _component_level_budget_removed,
            cv.Optional(CONF_TEXT_MAX, default=48): cv.int_range(min=16, max=256),
            cv.Optional(CONF_SUBMODULE_SIZE): cv.int_range(min=1),
            cv.Optional(CONF_WEB_ASSET): _web_asset,
            cv.Optional(CONF_AUTH): AUTH_SCHEMA,
            cv.Optional(CONF_LANG, default="en"): cv.one_of("en", "de", lower=True),
            cv.Optional(CONF_LAYOUT): LAYOUT_SCHEMA,
            cv.Required(CONF_TREE): cv.All(
                cv.ensure_list(_node_schema), cv.Length(min=1), _unique_segments
            ),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
    cv.only_with_framework("esp-idf"),
    _check_tree,
    _consume_sockets,
)


def _final_validate(config: ConfigType) -> ConfigType:
    full = fv.full_config.get()

    if "web_server" in full:
        raise cv.Invalid(
            "portal and web_server cannot be combined: both serve '/' on the one web_server_base, "
            "and web_server's auth defines/credentials would govern the portal's. The portal "
            "replaces web_server; remove 'web_server:'."
        )

    _check_tree(config)
    for node_id, node in _iter_tree(config[CONF_TREE], ""):
        for action in node.get(CONF_ACTIONS, []):
            if CONF_SELECT not in action:
                continue
            target = _entity_config(full, CONF_SELECT, action[CONF_SELECT])
            if target is not None:
                options = target.get(CONF_OPTIONS, [])
                for option in options:
                    try:
                        _select_option(str(option))
                    except cv.Invalid as err:
                        raise cv.Invalid(
                            f"select action {node_id}/{action[CONF_KEY]}: {err}"
                        ) from err
    _check_before_against_entities(config, full)
    config[CONF_RESOLVED_COMPONENTS] = sorted(
        key for key in full if key not in _NON_COMPONENT_TOP_LEVEL_KEYS
    )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


def _num(x: Any) -> Any:
    """Whole floats as ints in the hints JSON (`95.0` -> `95`)."""
    return int(x) if isinstance(x, float) and x.is_integer() else x


def _before_json(entries: list[ConfigType]) -> list[dict[str, Any]]:
    return [{"action": e[CONF_ACTION], "value": _num(e[CONF_VALUE])} for e in entries]


def build_ui_hints(config: ConfigType) -> dict[str, Any]:
    """The static UI hints of spec 4.9 from a validated config."""
    tabs = [
        {
            "label": tab[CONF_LABEL],
            "glance": list(tab[CONF_GLANCE]),
            "nodes": list(tab[CONF_NODES]),
        }
        for tab in config.get(CONF_LAYOUT, {}).get(CONF_TABS, [])
    ]
    values, actions, borrow = {}, {}, {}
    for node_id, node in _iter_tree(config[CONF_TREE], ""):
        for v in node.get(CONF_VALUES, []):
            hint = {}
            if v.get(CONF_EXPERT):
                hint["expert"] = True
            for key in (CONF_WARN, CONF_BAD):
                if key in v:
                    hint[key] = {
                        k: _num(v[key][k])
                        for k in (CONF_BELOW, CONF_ABOVE)
                        if k in v[key]
                    }
            for key in (CONF_WARN_WHEN, CONF_BAD_WHEN):
                if key in v:
                    hint[key] = v[key]
            if hint:
                values[f"{node_id}/{v[CONF_KEY]}"] = hint
        for a in node.get(CONF_ACTIONS, []):
            hint = {}
            for key in (CONF_CONFIRM, CONF_GROUP):
                if key in a:
                    hint[key] = a[key]
            if CONF_BEFORE in a:
                hint["before"] = _before_json(a[CONF_BEFORE])
            if hint:
                actions[f"{node_id}/{a[CONF_KEY]}"] = hint
        if CONF_BORROW in node:
            borrow[node_id] = [
                {
                    "action": b[CONF_ACTION],
                    **(
                        {"before": _before_json(b[CONF_BEFORE])}
                        if CONF_BEFORE in b
                        else {}
                    ),
                }
                for b in node[CONF_BORROW]
            ]
    return {
        "lang": config.get(CONF_LANG, "en"),
        "tabs": tabs,
        "values": values,
        "actions": actions,
        "borrow": borrow,
    }


def inject_ui(page: bytes, hints: dict[str, Any]) -> bytes:
    """Spec 4.9: every `/*PORTAL_UI*/null` in the page becomes the compact hints JSON, with `<`
    escaped so no string can close the surrounding <script>. No token -> the page unchanged."""
    token = UI_TOKEN.encode()
    if token not in page:
        return page
    text = json.dumps(hints, separators=(",", ":"), ensure_ascii=False).replace(
        "<", "\\u003c"
    )
    return page.replace(token, text.encode("utf-8"))


def _limit_initializer(v: ConfigType) -> str | None:
    """C++ aggregate initializer of core::ValueLimit, or None for a value without limits."""
    if not any(k in v for k in (CONF_WARN, CONF_BAD, CONF_WARN_WHEN, CONF_BAD_WHEN)):
        return None

    def f(x: float) -> str:
        return f"{float(x)!r}f"

    def bound(key: str) -> str:
        b = v.get(key, {})
        return (
            f"{{{str(CONF_BELOW in b).lower()}, {str(CONF_ABOVE in b).lower()}, "
            f"{f(b.get(CONF_BELOW, 0.0))}, {f(b.get(CONF_ABOVE, 0.0))}}}"
        )

    def when(key: str) -> str:
        return f"{str(key in v).lower()}, {str(bool(v.get(key, False))).lower()}"

    return f"{{{bound(CONF_WARN)}, {bound(CONF_BAD)}, {when(CONF_WARN_WHEN)}, {when(CONF_BAD_WHEN)}}}"


def _string_array(prefix: str, values: Sequence[str]) -> cg.MockObj:
    """A `static const char *const NAME[] = {...}` global, the shape Identity.owns and
    Identity.components need."""
    arr_id = ID(
        f"{prefix}_data",
        is_declaration=True,
        type=cg.global_ns.namespace("constexpr char * const"),
    )
    return cg.static_const_array(arr_id, cg.ArrayInitializer(*values))


def _provider_thunk_name(provider: str, args: ConfigType) -> str:
    """Deterministic, never from a counter: first letter of each declared arg name plus its
    resolved value, in the provider's declared order (`cells` + {a: 0, b: 3} ->
    `portal_prov_cells_a0_b3`)."""
    suffix = "".join(f"_{key[0]}{value}" for key, value in args.items())
    return f"portal_prov_{provider}{suffix}"


# `cg.add_global` lands this text right after `#include "esphome.h"` in main.cpp, so every
# compiled component's headers are visible with no include added to any component source. An
# absence predicate must return TRUE for a null source ("a node whose provider is not there is
# absent, never silently present"), which a provider's body folds into its own expression.
_ABSENT_THUNK_TEMPLATE = """
inline bool {name}(void *ctx) {{
  auto *source = static_cast<{cast} *>(*static_cast<void *const *>(ctx));
  {body}
}}
"""

_SERIES_THUNK_TEMPLATE = """
inline bool {name}(void *ctx, uint16_t index, esphome::portal::core::SeriesElement *out) {{
  auto *source = static_cast<{cast} *>(*static_cast<void *const *>(ctx));
  if (source == nullptr)
    return false;
  {body}
}}
"""


async def to_code(config: ConfigType) -> None:
    cg.add_define("USE_PORTAL")

    nodes = list(_iter_tree(config[CONF_TREE], ""))
    cg.add_define("PORTAL_MAX_NODES", len(nodes) + 1)  # +1 for the synthetic root
    cg.add_define(
        "PORTAL_MAX_VALUES", max(sum(len(n.get(CONF_VALUES, [])) for _, n in nodes), 1)
    )
    cg.add_define(
        "PORTAL_MAX_ACTIONS",
        max(sum(len(n.get(CONF_ACTIONS, [])) for _, n in nodes), 1),
    )
    cg.add_define("PORTAL_TEXT_MAX", config[CONF_TEXT_MAX])
    cg.add_define(
        "PORTAL_PATH_MAX", max(len("car"), *(len(path) for path, _ in nodes)) + 1
    )

    auth = config.get(CONF_AUTH)
    if auth is not None:
        cg.add_define("USE_WEBSERVER_AUTH")
        cg.add_define("USE_WEBSERVER_AUTH_DIGEST")

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    paren = await cg.get_variable(config[CONF_WEB_SERVER_BASE_ID])
    cg.add(var.set_base(paren))
    cg.add(paren.set_port(config[CONF_PORT]))

    asset_path = (
        Path(config[CONF_WEB_ASSET]) if CONF_WEB_ASSET in config else BUILTIN_ASSET
    )
    page = inject_ui(asset_path.read_bytes(), build_ui_hints(config))
    compressed = gzip.compress(page, compresslevel=9, mtime=0)
    asset = cg.progmem_array(config[CONF_WEB_ASSET_ID], list(compressed))
    cg.add(var.set_web_asset(asset, len(compressed)))

    cg.add(var.set_build(config[CONF_BUILD]))
    if CONF_BOARD in config:
        cg.add(var.set_board(config[CONF_BOARD]))
    if CONF_NODE_ID in config:
        cg.add(var.set_node_id(config[CONF_NODE_ID]))
    if CONF_MAC in config:
        cg.add(var.set_mac(config[CONF_MAC]))
    if auth is not None:
        cg.add(var.set_auth(auth[CONF_USERNAME], auth[CONF_PASSWORD]))

    owns = config[CONF_RESOLVED_OWNS]
    components_list = config[CONF_RESOLVED_COMPONENTS]
    owns_id = str(config[CONF_ID])
    owns_arr = (
        _string_array(f"{owns_id}_owns", owns) if owns else cg.RawExpression("nullptr")
    )
    components_arr = (
        _string_array(f"{owns_id}_components", components_list)
        if components_list
        else cg.RawExpression("nullptr")
    )
    cg.add(var.set_owns(owns_arr, len(owns)))
    cg.add(var.set_components(components_arr, len(components_list)))

    null = cg.RawExpression("nullptr")
    owner = config[CONF_ID]
    node_rows = []
    value_rows = []
    text_count = 0
    series_rows = []
    action_rows = []
    series_id = cg.unique_global_id(
        f"{owner}_series", portal_core_ns.struct("SeriesDef")
    )
    provider_contexts = {}

    def table(name: str, type_name: str, rows):
        if not rows:
            return null
        table_id = cg.unique_global_id(
            f"{owner}_{name}", portal_core_ns.struct(type_name)
        )
        return cg.static_const_array(
            table_id, cg.ArrayInitializer(*rows, multiline=True)
        )

    def row(**fields):
        initializer = cg.StructInitializer(
            cg.RawExpression(""),
            *((key, null if value is None else value) for key, value in fields.items()),
        )
        # ArrayInitializer indents the first line of each element only.
        return cg.RawExpression(str(initializer).replace("\n", "\n  "))

    async def provider_context(source_id: ID, cast: str):
        key = (str(source_id), cast)
        if key not in provider_contexts:
            source = await cg.get_variable(source_id)
            slot = cg.unique_global_id(
                f"{owner}_provider_source_{len(provider_contexts)}",
                cg.void.operator("ptr"),
            )
            cg.new_variable(slot, cg.RawExpression(f"static_cast<{cast} *>({source})"))
            provider_contexts[key] = cg.RawExpression(f"&{slot}")
        return provider_contexts[key]

    # Every value's limits, in value order; one static const table (flash), indexed by slot.
    limit_inits: list[str] = []
    # switch_off evidence (spec 4.6): the first action, pre-order, bound to the same switch.
    action_of_switch: dict[str, str] = {}
    for node_id, node in nodes:
        for action_conf in node.get(CONF_ACTIONS, []):
            if CONF_SWITCH in action_conf:
                action_of_switch.setdefault(
                    str(action_conf[CONF_SWITCH]), f"{node_id}/{action_conf[CONF_KEY]}"
                )

    def emit_limit(value_conf: ConfigType) -> int:
        """The value's 1-based slot in the limits table, 0 without limits."""
        init = _limit_initializer(value_conf)
        if init is None:
            return 0
        limit_inits.append(init)
        return len(limit_inits)

    # One thunk per distinct (provider, args), deduplicated by its deterministic name and scoped
    # to this call: dedup must hold within one image and never leak across validation runs.
    emitted_thunks: set[str] = set()

    def emit_thunk(
        registry: Mapping[str, dict[str, Any]],
        provider: str,
        args: ConfigType,
        template: str,
    ) -> str:
        spec = registry[provider]
        name = _provider_thunk_name(provider, args)
        if name not in emitted_thunks:
            emitted_thunks.add(name)
            body = spec["body"].format(**args)
            cg.add_global(
                cg.RawStatement(
                    template.format(name=name, cast=spec["cast"], body=body)
                )
            )
        return name

    value_bindings = (
        (CONF_SENSOR, sensor.Sensor, "READING_KIND_NUMBER"),
        (CONF_TEXT_SENSOR, text_sensor.TextSensor, "READING_KIND_TEXT"),
        (CONF_BINARY_SENSOR, binary_sensor.BinarySensor, "READING_KIND_BOOL"),
    )
    action_bindings = (
        (CONF_SWITCH, switch.Switch, "CONTROL_SWITCH"),
        (CONF_BUTTON, button.Button, "CONTROL_BUTTON"),
        (CONF_SELECT, select.Select, "CONTROL_SELECT"),
        (CONF_NUMBER, number.Number, "CONTROL_NUMBER"),
    )
    reading_kind = portal_core_ns.enum("ReadingKind", is_class=True)
    control_kind = portal_core_ns.enum("Control", is_class=True)

    async def emit_series(series_conf: ConfigType):
        element = null
        ctx = null
        if CONF_PROVIDER in series_conf:
            provider = series_conf[CONF_PROVIDER]
            spec = SERIES_PROVIDERS[provider]
            args = {key: series_conf[key] for key in spec["args"]}
            element = cg.RawExpression(
                emit_thunk(SERIES_PROVIDERS, provider, args, _SERIES_THUNK_TEMPLATE)
            )
            ctx = await provider_context(series_conf[CONF_SOURCE], spec["cast"])
        pack_index_base = series_conf.get(CONF_RESOLVED_PACK_INDEX_BASE)
        unit = series_conf.get(CONF_UNIT)
        index_frame = series_conf[CONF_INDEX_FRAME]
        ref = cg.RawExpression(f"&{series_id}[{len(series_rows)}]")
        series_rows.append(
            row(
                key=series_conf[CONF_KEY],
                label=series_conf[CONF_LABEL],
                unit=unit if unit is not None else null,
                index_frame=index_frame if index_frame is not None else null,
                index_base=series_conf[CONF_INDEX_BASE],
                pack_index_base=pack_index_base if pack_index_base is not None else 0,
                pack_index_known=pack_index_base is not None,
                count=series_conf[CONF_COUNT],
                decimals=series_conf[CONF_DECIMALS],
                element=element,
                ctx=ctx,
            )
        )
        return ref

    async def emit(node_conf: ConfigType, dotted_id: str, parent_index: int) -> None:
        nonlocal text_count
        index = len(node_rows)
        absent_fn = null
        absent_ctx = null
        absent_evidence = null
        absent_when = node_conf.get(CONF_ABSENT_WHEN)
        if absent_when is not None:
            provider = absent_when[CONF_PROVIDER]
            spec = ABSENT_PROVIDERS[provider]
            args = {key: absent_when[key] for key in spec["args"]}
            absent_fn = cg.RawExpression(
                emit_thunk(ABSENT_PROVIDERS, provider, args, _ABSENT_THUNK_TEMPLATE)
            )
            absent_ctx = await provider_context(absent_when[CONF_SOURCE], spec["cast"])
            if spec.get("evidence"):
                absent_evidence = spec["evidence"]
            if spec.get("action_evidence"):
                ref = action_of_switch.get(str(absent_when[CONF_SOURCE]))
                absent_evidence = f'"action":"{ref}"' if ref is not None else null

        values = node_conf.get(CONF_VALUES, [])
        actions = node_conf.get(CONF_ACTIONS, [])
        roles = node_conf.get(CONF_ROLES_AVAILABLE)
        unknown = node_conf.get(CONF_UNKNOWN_WHEN)
        # Every node goes through budget derivation, including the synthetic root.
        budget = node_conf[CONF_BUDGET_MS]
        series = (
            await emit_series(node_conf[CONF_SERIES])
            if CONF_SERIES in node_conf
            else null
        )
        node_rows.append(
            row(
                id=dotted_id,
                kind=node_conf[CONF_KIND],
                label=node_conf[CONF_LABEL],
                parent=parent_index,
                value_first=len(value_rows),
                value_count=len(values),
                budget_ms=budget if budget is not None else 0,
                budget_known=budget is not None,
                on_demand=node_conf.get(CONF_ON_DEMAND, False),
                absent_why=node_conf.get(CONF_ABSENT, null),
                role=node_conf.get(CONF_ROLE, null),
                roles_available=",".join(roles) if roles else null,
                unknown_value_key=unknown[CONF_VALUE] if unknown else null,
                unknown_equals=unknown[CONF_EQUALS] if unknown else null,
                unknown_why=unknown[CONF_WHY] if unknown else null,
                trust_value_key=node_conf.get(CONF_TRUST_FROM, null),
                series=series,
                absent_fn=absent_fn,
                absent_ctx=absent_ctx,
                absent_evidence=absent_evidence,
                action_first=len(action_rows),
                action_count=len(actions),
            )
        )
        for conf in values:
            key, entity_type, kind = next(
                binding for binding in value_bindings if binding[0] in conf
            )
            value_index = len(value_rows)
            entity = await cg.get_variable(conf[key])
            cg.add(
                var.set_value_entity(
                    value_index,
                    cg.RawExpression(f"static_cast<{entity_type} *>({entity})"),
                )
            )
            unit = conf.get(CONF_UNIT)
            text_slot = 0
            if key == CONF_TEXT_SENSOR:
                text_slot = text_count
                text_count += 1
            value_rows.append(
                row(
                    key=conf[CONF_KEY],
                    label=conf[CONF_LABEL],
                    unit=unit if unit is not None else null,
                    decimals=0 if key == CONF_BINARY_SENSOR else conf[CONF_DECIMALS],
                    kind=getattr(reading_kind, kind),
                    text_slot=text_slot,
                    limit_slot=emit_limit(conf),
                )
            )
        for conf in actions:
            key, entity_type, control = next(
                binding for binding in action_bindings if binding[0] in conf
            )
            entity = await cg.get_variable(conf[key])
            cg.add(
                var.set_action_entity(
                    len(action_rows),
                    cg.RawExpression(f"static_cast<{entity_type} *>({entity})"),
                )
            )
            action_rows.append(
                row(
                    key=conf[CONF_KEY],
                    label=conf[CONF_LABEL],
                    control=getattr(control_kind, control),
                    decimals=conf[CONF_DECIMALS] if key == CONF_NUMBER else 0,
                )
            )
        for child in node_conf.get(CONF_CHILDREN, []):
            child_id = (
                child[CONF_SEGMENT]
                if index == 0
                else f"{dotted_id}.{child[CONF_SEGMENT]}"
            )
            await emit(child, child_id, index)

    # The synthetic root (id and kind stay `car` for wire compatibility): `tree:` is its
    # children. It never passes through NODE_SCHEMA, so it is put through the same budget
    # derivation rather than handed a hand-written value.
    await emit(
        _apply_derived_budget(
            {
                CONF_KIND: "car",
                CONF_LABEL: config[CONF_ROOT_LABEL],
                CONF_SEGMENT: "car",
                CONF_CHILDREN: config[CONF_TREE],
            }
        ),
        "car",
        0xFFFF,
    )

    if series_rows:
        cg.static_const_array(
            series_id, cg.ArrayInitializer(*series_rows, multiline=True)
        )
    cg.add(var.set_nodes(table("nodes", "NodeDef", node_rows), len(node_rows)))
    cg.add(var.set_values(table("values", "ValueDef", value_rows), len(value_rows)))
    cg.add_define("PORTAL_TEXT_VALUES", text_count)
    cg.add(
        var.set_actions(table("actions", "ActionDef", action_rows), len(action_rows))
    )

    if limit_inits:
        table = f"{config[CONF_ID]}_limits"
        rows = ",\n    ".join(limit_inits)
        cg.add_global(
            cg.RawStatement(
                f"static const esphome::portal::core::ValueLimit {table}[] = {{\n    {rows},\n}};"
            )
        )
        cg.add(var.set_limits(cg.RawExpression(table), len(limit_inits)))


# The one provider the portal ships (spec 4.6): the node is absent while a switch is off. Its
# evidence names the first action bound to the same switch (resolved in to_code).
register_absent_provider(
    "switch_off",
    args={},
    source_type=switch.Switch,
    body="return source == nullptr || !source->state;",
    default_why="switched_off",
)
ABSENT_PROVIDERS["switch_off"]["action_evidence"] = True
