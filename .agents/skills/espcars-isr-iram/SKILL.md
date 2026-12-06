---
name: espcars-isr-iram
description: Review ISR and IRAM safety when interrupt handlers, shared state, lock-free code or task contexts change.
---

# ISR and IRAM review

Sources: [AGENTS.md](../../../AGENTS.md),
[CONVENTIONS.md](../../../docs/CONVENTIONS.md),
[architecture contexts](../../../docs/robustness/gap-architecture.md), and
[review cg#2/cg#3](../../../docs/REVIEW-esphome-2026-11.md).
Distinguish ISR, any-task and loop-only entry points. `gateway_core.h` stays
ESPHome- and IDF-free. ISR/lock-free changes require new `tests/host/` cases;
a concurrency change requires a case with a real thread.

ESPHome 2026.11.0 uses ESP-IDF 5.5.6 (recorded in review cg#1). Keep the
versioned references for
[IRAM-safe interrupt handlers](https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32/api-reference/system/intr_alloc.html#iram-safe-interrupt-handlers)
and [external-RAM restrictions](https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32/api-guides/external-ram.html#restrictions).
The version matches the pinned framework; live URL checks remain required
when network access is available.

## Checklist

- No heap use, blocking locks, `ESP_LOG*` or non-`FromISR` RTOS calls in ISR context.
- Put `IRAM_ATTR` on the ISR and everything it calls; check the whole call graph.
- ISR-accessed storage lives in internal RAM, including referenced constants.
- ISR↔loop state goes only through the existing ring, seqlock and `portMUX` patterns.
- Upstream's instruction not to ask for locks around main-loop state does **not**
  cover ISR- or task-shared state.
