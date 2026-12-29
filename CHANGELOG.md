# Changelog

Releases are git tags. Pin one with `github://kipp-ing/ESPCars@v0.2`; `main` can change at any time.
A config or behaviour change that can break an existing setup is listed under "Breaking".

## Unreleased

- `can_gateway`: `observe_timestamps` gives C++ subscribers the receive time of each frame, `observe_tx` reports the
  frames that were really transmitted, with the time. Both are off by default (#346).
- `can_gateway`: `GatewayPort::waiting_for_bus()` tells whether a port still waits for a free bus at startup.
  A successful retry clears it before publishing state, and failed setup clears it on every port.
- `uds`: `uds.set_polling` pauses only the scheduled polls; `uds.read`, `uds.execute` and `uds.raw` keep working.
- `isotp`: C++ consumers can query `tx_started()` to see whether the port accepted the first outgoing frame.
- `uds`: the trigger `on_raw_response` delivers the final answer to a `uds.raw`, positive or negative.
  Replies received before the port accepts a request's first frame count as foreign for all request types.
- `uds`: a due poll goes between queued requests and keeps its turn when the transport is busy.
- `sd_logger`: optional entities for Home Assistant: `logging`, `state`, `card_fill`, `lost_records` and
  `uncollected_files`. See "State entities" in the user guide.
- `sd_logger`: `write_lost` now includes the records still in the write buffer when the log closes while the card is
  full.
- `sd_logger`: a write no longer fails because the heap is empty; that stopped the log until the next restart. The
  SD driver's buffer is now allocated once. Seen on the ESP32-C5 with ESP-IDF 5.5.6 and PSRAM.
- `sd_logger`: chunk downloads are refused (`503`) or paused while the DMA-capable internal heap is low.
- `sd_logger`: mount indexes the newest unconfirmed chunks first. With retention enabled, mount prunes
  surplus and rotation recycles the oldest eligible chunk, preferring confirmed chunks. Uncollected
  deletions appear in `#gap`.

## v0.2

Update from v0.1 if you use a `listen_only` port with ESP-IDF 5.5, see the third entry.

**Tested with** ESPHome 2026.12.2 and ESP-IDF 6.1.1 on ESP32, ESP32-C6 and ESP32-C5.

- `can_gateway`: supports ESP-IDF 6.1, the default of ESPHome 2026.12; `esp32: framework: version: 5.5.6` is no longer
  needed. 5.5.x still works (#326).
- `can_gateway`: on the classic ESP32 a port sends again after the driver's receive workaround has hit a bus-off, and
  always takes the full recovery time (#331).
- `can_gateway`: with ESP-IDF 5.5.x the driver's hardware workarounds were missing unless another component, such as an
  ADC sensor, happened to enable them. A `listen_only` port on the ESP32, S2, S3 or C3 could then send dominant error
  frames. They are now always built in. v0.1 is affected.
- `can_gateway`: an ESP-IDF version other than 5.5.x or 6.1.x is rejected by the configuration check.

## v0.1

First release. Before it, `external_components` could only follow `main`.

**Tested with** ESPHome 2026.12.2 and ESP-IDF 5.5.6 on ESP32, ESP32-C6 and ESP32-C5. Minimum ESPHome is 2026.11.0.
ESPHome 2026.12 defaults to ESP-IDF 6.1, which `can_gateway` refuses: set `esp32: framework: version: 5.5.6`.

**Components:** `can_gateway`, `linbus`, `isotp`, `uds`, `ccp`, `sd_logger`, `portal`.

### If you followed `main` before

Breaking:

- `isotp.send`: a quoted `data: "0x22"` is now sent as text, not as one byte. Write byte lists as `[0x22]` (#301).
- `can_gateway`: the ESP32-C5 works without an opt-in. Delete `allow_unverified_hal: true` (#70).

Changed:

- `sd_logger`: with the record ring in PSRAM the defaults are `buffer_depth: 8192` and `log_tap_queue_depth: 256`.
- `can_gateway`: after a bus-off a port recovers on all three chips; fixed are a mute port, duplicate frames and a
  bus-off that never ended (#298, #328, #330). A C5 port with a stuck RXD waits and reports it instead of blocking
  the boot (#329).

### Known limits

- Classic ESP32: a driver workaround that hits a bus-off can stop a port from sending. Seen once (#331).
- `portal`: a form value with an encoded NUL is cut short and accepted (#324).
- `ccp`: a DAQ stop is not sent again after a timeout (#322).
- ESP-IDF 6.1 is not supported yet (#326).
- Bus faults were injected on the bench, not made with a real short circuit or a dead transceiver.
