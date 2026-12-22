# Portal bench checklist (PS-M2-06..13, PS-M3-06/07, PS-M5-*, PS-M6-05/07)

## Automated: `script/hil/portal_check.py`

Image [portal-check-yellow.yaml](../hil/portal-check-yellow.yaml) (Yellow, template entities only;
usage in [HIL.md](../hil/HIL.md#portal_check-on-yellow-wifi)). Exit 0: all rows pass, 1: a row
failed, 2: no evidence.

```bash
.venv/bin/python script/hil/bench_lock.py run --purpose "portal check" cyan yellow purple -- bash -c '
  .venv/bin/python script/hil/hil_flash.py yellow tests/hil/portal-check-yellow.yaml || exit
  .venv/bin/python script/hil/portal_check.py --out "/tmp/portal-$(date +%Y%m%d-%H%M%S)"; rc=$?
  script/hil/flash.sh && .venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75 && exit $rc
'
```

| row | what must hold |
|---|---|
| `state-open`, `page-open` | 200 without login; state chunked and valid; page gzip, no-store, nosniff, CSP (M2-06, M2-09) |
| `query-rules` | 400 / 404 / 204 per PTL-HTTP-3/4, longest dotted path with `after`, `?after=` after a POST (M2-08, M3-05) |
| `login`, `not-found`, `replay` | 401 + Digest challenge, 404 only with login; replayed, foreign-route, unknown, evicted and expired (5 min) nonces refused, `stale=TRUE` only for right credentials (M3-07, #187) |
| `round-trips`, `refusals`, `button-bodies`, `transport` | switch, select, number, form; 400/422 recorded in the tree; button bodies refused (#188); 411 and form > 1 KiB recorded nowhere |
| `origin` | foreign origin 403 on JSON, form, button, anonymous and GET with no action; same origin 202 with login, 401 without (#143 P9-06) |
| `utf8-nul`, `numbers` | 63-byte UTF-8 option accepted, oversized and NUL refused; large and non-finite numbers in actions and sensors (#143 P9-07) |
| `busy`, `parallel`, `body-bleed` | only 202/409/503 (503 empty) for authenticated POSTs under load with valid states; 100 alternating bodies each match their request |
| `limit`, `switch-off` | crossing advances `seq` with `limit` evidence; `switch_off` node absent after switching off over the portal (#83) |
| `toggle-polling` | 30 `switch_off` toggles while polling, every state valid and consistent (#143 P9-07) |
| `heap`, `stack` | largest block shrinks by 1 KB at most over 600 state requests; httpd stack high-water >= 1024 B (#83, M2-07) |
| `no-reboot`, `restart-load` | no unexpected reboot; restart under a POST loop gives exactly one software reset (B1) |

## Last automated run: 2026-12-22, Yellow (ESP32-C5), ESPHome 2026.12.2 (0075824)

22 of 23 rows green, the same as on 2026.11.0 (c76414a) the same day. **`utf8-nul` fails on `nul_form`** ([#324](https://github.com/kipp-ing/ESPCars/issues/324)): a form body `value=run%00` answers 202 and
sets `run` instead of 400 `invalid_body` (PTL-ACT-10); ESPHome's `web_server_idf` hands the portal
the decoded value cut at the NUL. httpd stack high-water 1412 B free; largest free block unchanged
(131072 B) over 600 state requests. Ring `verify.py` green afterwards.

## Manual

Test image `tests/components/portal/test.esp32-c6-idf.yaml` (no bus component). `H=<board ip>`.

| step | command | expect |
|---|---|---|
| AP fallback (phone) | join the AP, `curl -si http://192.168.4.1/`, `/api/v1/state`, `/wifi`, `/config.json`, `/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`, `/zzz` | page, state with `wifi_setup` link, WiFi page, JSON, then 302 `Location: http://192.168.4.1/` x4 (M2-10, M2-12) |
| AP toggle while polling | take the AP up and down with the page open | `links` follows, `seq` advances (#143 P9-07) |
| page: toggle / dropdown | click the logging toggle, pick a mode | result chip appears without clicking elsewhere, `seq` in the header follows the board (M3-10) |
| page: clocks | leave the page idle 15 s | `up …` and the chip ages keep counting (M3-10) |
| page: Digest | wait five minutes after a press and press again | no credential prompt (#187) |
| page: prerequisites | press a button with `before:`, cut the network in between | the sequence aborts with a visible error (#143 P9-06) |
| OTA under load | OTA the same image during a POST loop | no panic, no reboot loop (B1) |
| no-auth image | a build without actions or `auth:` | state 200; no action POST route; adding an action without auth fails config validation (#188) |

No board evidence is possible for the 503 on a lock or loop timeout (not provokable over HTTP; host
tests) and for non-finite series elements (no series provider ships).

## Last manual run: 2026-10-12, ESP32-C6, ESPHome 2026.7.0 (8695e40)

All rows green, the page rows after the fix in 8695e40. Idle heap of the test image 285-290 KB free,
largest block 264 KB. AP fallback checked with a phone: portal, captive redirects, Digest prompt on
an action, `/wifi`. Note: credentials saved through `/wifi` bring the board back over DHCP, not on
its `manual_ip` (find it via `<name>.local`); the next image uses its YAML networks again.
