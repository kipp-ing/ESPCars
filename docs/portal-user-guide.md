# portal — Local portal

Supported platform: **ESP32 with ESP-IDF only**. Arduino and non-ESP32
targets are rejected during config validation. The compile fixtures use ESP32-C6. This component has no independent TWAI/C5 restriction.

Worked configurations are in `tests/components/portal/common*.yaml`. Validate
or compile them with `script/test_build_components.py` and the corresponding
`test[-variant].<target>-idf.yaml` path. Schema reference expansion is P7.

Viewing is public. Declaring `actions:` requires `auth:` with nonempty `username` and `password`
under `portal:`; add those credentials to migrate an older action config, or remove all actions.
`auth:` over plain HTTP is not a guard against someone on the same network: Digest does not encrypt
traffic or authenticate the body. The portal checks the echoed request URI and strictly increasing
nonce counts using eight fixed slots with five-minute expiry; expiry or eviction needs a fresh login
challenge. Keep the device on a protected network.

Button POSTs accept an empty body or `{}`. A JSON object with any key or a nonempty form body is
refused with `400 invalid_body`, including `{"value":false}`, `{"x":1}` and `value=off`.
