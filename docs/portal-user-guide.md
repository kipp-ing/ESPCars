# portal — Local portal

Supported platform: **ESP32 with ESP-IDF only**. Arduino and non-ESP32
targets are rejected during config validation. The compile fixtures use ESP32-C6 and ESP32-C5. This component has no independent TWAI/C5 restriction.

With guaranteed `psram:` (`ignore_not_found: false`, with PSRAM enabled), the
portal allocates its value samples, text storage, request copies and 4 KiB
HTTP chunk buffer in PSRAM at setup. The total depends on the configured value
count and `text_max` (36,096 bytes in the full-app C5 fixture). The
`Value buffers` line in `dump_config` reports placement and size, or reports an
allocation failure if the portal could not start.

Worked configurations are in `tests/components/portal/common*.yaml`. Validate
or compile them with `script/test_build_components.py` and the corresponding
`test[-variant].<target>-idf.yaml` path. Schema reference expansion is P7.

Viewing is public. Declaring `actions:` requires `auth:` with nonempty `username` and `password`
under `portal:`; add those credentials to migrate an older action config, or remove all actions.
`auth:` over plain HTTP is not a guard against someone on the same network: Digest does not encrypt
traffic or authenticate the body. The portal checks the echoed request URI and strictly increasing
nonce counts using eight fixed slots with five-minute expiry. After expiry, eviction or a reboot the
next action gets a challenge marked `stale=TRUE`, and the browser retries with its cached credentials
instead of asking again. Fresh challenges reuse expired or never-used slots first, so unauthenticated
requests cannot evict a nonce in use unless all eight are. Keep the device on a protected network.

Path-rewriting reverse proxies are unsupported: Digest binds the request path and query, so a proxy
that changes either makes every action fail with 401. With the logger at DEBUG, each refusal names its
reason (`action refused: ...`: malformed header, URI differs from the request target, nonce unknown or
expired, nonce count not increasing, credentials do not match).

Button POSTs accept an empty body or `{}`. A JSON object with any key or a nonempty form body is
refused with `400 invalid_body`, including `{"value":false}`, `{"x":1}` and `value=off`.

A text sensor that publishes an empty string `""` is shown as not available (the value is SNA and
its node `degraded` with `entities_unavailable`), because a text sensor has no NaN and sources such
as uds publish `""` for "no data". For a different display, declare `unknown_when` on the node with
`equals: ""` (the node then shows `unknown`), or bind a template text sensor that maps `""` to a
placeholder of your choice.
