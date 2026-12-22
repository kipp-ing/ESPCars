# portal tests

Everything here is fictional (vehicle "demo", MACs `02:00:00:00:00:xx`). Contract:
`docs/portal-spec.md`, coverage per requirement in its §12. Run: `.venv/bin/python -m pytest tests/portal -q`, `make -C tests/host`,
`.venv/bin/python script/test_build_components.py config tests/components/portal/test*.yaml`.

| file | tier |
|---|---|
| `test_schema.py` | py: YAML schema accept/reject |
| `test_config_full.py` | py: assembled-config rules via the ESPHome loader |
| `test_registry.py`, `fixtures/ext/` | py: provider registry + codegen thunks |
| `test_codegen.py` | py: `esphome compile --only-generate` (defines, port, asset bytes, owns) |
| `test_wire_schema.py`, `wire.py` | py: `script/portal_schema.py` rule table |
| `test_envelope_parity.py`, `fixtures/envelopes/` | py + host emitter (`tests/host/emit_portal_envelope.cpp`) |
| `test_handler_rules.py` | py: grep-level handler rules (shutdown, body reset, 503) |
| `BENCH.md` | bench check: the automated rows and the manual remainder |
| `test_asset.py` | py: component sources, built-in page, privacy |
| `test_page_core.py` | py + node: page core repaint hold and local clocks |
| `tests/host/test_portal_core.cpp`, `test_portal_actions.cpp` | host C++ (ASan/UBSan) |
| `tests/components/portal/` | cfg + cc |
