// Q3-6 fuzz target: the portal's request parsers (components/portal/portal_core.h), pure:
// form_value, evaluate_action_text, evaluate_action_json, match_route and parse_after, all on
// the same fuzzed body. ActionDef/ActionSample shapes follow tests/host/test_portal_actions.cpp.
//
// Input layout:
//   byte 0   bits 0-1 control (SWITCH, BUTTON, SELECT, NUMBER); bit 2 sample.enabled; bit 3 busy;
//            bit 4 has_min; bit 5 has_max; bit 6 has_value (form text); bit 7 decoded_len = SIZE_MAX
//            (the NUL-terminated form of evaluate_action_text) instead of the body length
//   byte 1   min, byte 2 max: int8 / 4 (so the range has quarter steps and may be inverted)
//   byte 3   form_value output capacity (0..255)
//   byte 4   bit 0 declare an oversized body (Content-Length 257 + byte 5); bit 1 route is_post;
//            bit 2 has_actions; bit 3 ap_active
//   byte 5   oversize amount
//   rest     the body: a form or JSON body, a route path and a parse_after argument at once
//
// Invariants (abort on violation):
//   - form_value: true => out holds a NUL within cap (strlen(out) < cap) and equals a reference
//     decode of the first `value=` pair; false => out is empty (cap > 0). The reference mirrors
//     production's rules (the `amp - i >= 3` percent rule, first pair wins, cap 0 => false), so it
//     is not independent: it catches memory errors and regressions, not a shared misreading;
//   - evaluate_action_*: disabled => 409 DISABLED; busy => BUSY 409; Content-Length > 256 =>
//     400 BODY_TOO_LARGE (in that order); ACCEPT => 202 QUEUED and the value is within the def
//     (switch: BOOL; select: one of the options; number: finite and inside [min, max] when set);
//     REFUSE => 400/409/422 with a refusal code; value text always NUL-terminated;
//   - match_route: ACTION => POST, has_actions, node/key inside the path before '?', node has no
//     '/', node + '/' + key is the rest of the path; PAGE/STATE/REDIRECT => GET and the exact
//     path (REDIRECT only with ap_active);
//   - parse_after: ok <=> the text is 1+ ASCII digits with value <= UINT32_MAX; ok => to_string(v)
//     equals the input without leading zeros.

#include "fuzz_common.h"
#include "portal_core.h"

#include <cmath>
#include <cstring>
#include <string>

using namespace esphome::portal::core;

namespace {

FUZZ_COUNTER(portal_form_found);
FUZZ_COUNTER(portal_form_absent);
FUZZ_COUNTER(portal_json_accept);
FUZZ_COUNTER(portal_json_refuse);
FUZZ_COUNTER(portal_text_accept);
FUZZ_COUNTER(portal_text_refuse);
FUZZ_COUNTER(portal_busy);
FUZZ_COUNTER(portal_too_large);
FUZZ_COUNTER(portal_route_action);
FUZZ_COUNTER(portal_route_get);
FUZZ_COUNTER(portal_after_ok);
FUZZ_COUNTER(portal_after_rejected);

const char *const OPTS[] = {"one", "two", "three"};

int hexv(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

/// Reference decode of the first `value=` pair; false if absent, NUL-containing or >= cap.
bool reference_form_value(const char *body, size_t len, size_t cap, std::string *out) {
  if (cap == 0)
    return false;  // not even room for the terminator
  size_t pos = 0;
  while (pos <= len) {
    size_t amp = pos;
    while (amp < len && body[amp] != '&')
      amp++;
    if (amp - pos >= 6 && std::memcmp(body + pos, "value=", 6) == 0) {
      out->clear();
      for (size_t i = pos + 6; i < amp; i++) {
        char ch = body[i];
        if (ch == '+') {
          ch = ' ';
        } else if (ch == '%' && amp - i >= 3 && hexv(body[i + 1]) >= 0 && hexv(body[i + 2]) >= 0) {
          ch = static_cast<char>(hexv(body[i + 1]) * 16 + hexv(body[i + 2]));
          i += 2;
        }
        if (ch == '\0' || out->size() + 1 >= cap)
          return false;
        out->push_back(ch);
      }
      return true;
    }
    if (amp == len)
      break;
    pos = amp + 1;
  }
  return false;
}

void check_outcome(const ActionDef &def, const ActionSample &sample, bool busy, size_t body_len,
                   const ActionOutcome &o) {
  FUZZ_CHECK(std::memchr(o.value.text, '\0', ACTION_TEXT_MAX) != nullptr);
  const bool enabled =
      def.control == Control::CONTROL_SWITCH || def.control == Control::CONTROL_BUTTON || sample.enabled;
  if (!enabled) {
    FUZZ_CHECK(o.verdict == Verdict::VERDICT_REFUSE && o.http == 409 && o.code == ActionCode::ACTION_CODE_DISABLED);
    return;
  }
  if (busy) {
    FUZZ_HIT(portal_busy);
    FUZZ_CHECK(o.verdict == Verdict::VERDICT_BUSY && o.http == 409);
    return;
  }
  FUZZ_CHECK(o.verdict != Verdict::VERDICT_BUSY);
  if (body_len > ACTION_BODY_MAX) {
    FUZZ_HIT(portal_too_large);
    FUZZ_CHECK(o.verdict == Verdict::VERDICT_REFUSE && o.http == 400 &&
               o.code == ActionCode::ACTION_CODE_BODY_TOO_LARGE);
    return;
  }
  if (o.verdict == Verdict::VERDICT_REFUSE) {
    FUZZ_CHECK(o.http == 400 || o.http == 409 || o.http == 422);
    FUZZ_CHECK(o.code != ActionCode::ACTION_CODE_NONE && o.code != ActionCode::ACTION_CODE_QUEUED &&
               o.code != ActionCode::ACTION_CODE_APPLIED);
    return;
  }
  FUZZ_CHECK(o.verdict == Verdict::VERDICT_ACCEPT && o.http == 202 && o.code == ActionCode::ACTION_CODE_QUEUED);
  switch (def.control) {
    case Control::CONTROL_SWITCH:
      FUZZ_CHECK(o.value.kind == ValueKind::VALUE_KIND_BOOL);
      break;
    case Control::CONTROL_SELECT: {
      FUZZ_CHECK(o.value.kind == ValueKind::VALUE_KIND_TEXT);
      bool known = false;
      for (uint16_t i = 0; i < sample.option_count; i++)
        known = known || std::strcmp(sample.options[i], o.value.text) == 0;
      FUZZ_CHECK(known);
      break;
    }
    case Control::CONTROL_NUMBER:
      FUZZ_CHECK(o.value.kind == ValueKind::VALUE_KIND_NUMBER && std::isfinite(o.value.number));
      FUZZ_CHECK(!sample.has_min || o.value.number >= sample.min);
      FUZZ_CHECK(!sample.has_max || o.value.number <= sample.max);
      break;
    case Control::CONTROL_BUTTON:
      break;
  }
}

void check_route(bool is_post, const char *path, bool has_actions, bool ap_active) {
  const RouteMatch m = match_route(is_post, path, has_actions, ap_active);
  const size_t len = std::strcspn(path, "?");
  switch (m.route) {
    case Route::ROUTE_ACTION: {
      FUZZ_HIT(portal_route_action);
      static const char PREFIX[] = "/api/v1/actions/";
      const size_t plen = sizeof(PREFIX) - 1;
      FUZZ_CHECK(is_post && has_actions && len > plen && std::memcmp(path, PREFIX, plen) == 0);
      FUZZ_CHECK(m.node == path + plen && m.node_len >= 1 && m.key_len >= 1);
      FUZZ_CHECK(std::memchr(m.node, '/', m.node_len) == nullptr && m.node[m.node_len] == '/');
      FUZZ_CHECK(m.key == m.node + m.node_len + 1 && m.key + m.key_len == path + len);
      FUZZ_CHECK(std::memchr(m.key, '/', m.key_len) == nullptr);
      break;
    }
    case Route::ROUTE_PAGE:
      FUZZ_HIT(portal_route_get);
      FUZZ_CHECK(!is_post && len == 1 && path[0] == '/');
      break;
    case Route::ROUTE_STATE:
      FUZZ_HIT(portal_route_get);
      FUZZ_CHECK(!is_post && len == 13 && std::memcmp(path, "/api/v1/state", 13) == 0);
      break;
    case Route::ROUTE_REDIRECT:
      FUZZ_HIT(portal_route_get);
      FUZZ_CHECK(!is_post && ap_active);
      break;
    case Route::ROUTE_NONE:
      FUZZ_CHECK(m.node == nullptr && m.key == nullptr);
      break;
  }
  if (m.route != Route::ROUTE_ACTION)
    FUZZ_CHECK(m.node == nullptr && m.node_len == 0 && m.key == nullptr && m.key_len == 0);
}

void check_after(const char *text) {
  uint32_t v = 0xDEADBEEF;
  const bool ok = parse_after(text, &v);
  bool want = *text != '\0';
  uint64_t ref = 0;
  for (const char *p = text; want && *p != '\0'; p++) {
    want = *p >= '0' && *p <= '9';
    ref = ref * 10 + static_cast<uint64_t>(*p - '0');
    want = want && ref <= UINT32_MAX;
  }
  FUZZ_CHECK(ok == want);
  if (!ok) {
    FUZZ_HIT(portal_after_rejected);
    FUZZ_CHECK(v == 0xDEADBEEF);
    return;
  }
  FUZZ_HIT(portal_after_ok);
  const char *canonical = text;
  while (canonical[0] == '0' && canonical[1] != '\0')
    canonical++;
  FUZZ_CHECK(std::to_string(v) == canonical);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz::Reader in(data, size);
  const uint8_t cfg = in.u8();
  const int8_t lo = static_cast<int8_t>(in.u8());
  const int8_t hi = static_cast<int8_t>(in.u8());
  const uint8_t cap = in.u8();
  const uint8_t flags = in.u8();
  const uint8_t over = in.u8();
  size_t len = 0;
  const uint8_t *rest = in.take(in.remaining(), &len);

  ActionDef def{};
  def.key = "k";
  def.label = "k";
  def.control = static_cast<Control>(cfg & 0x03);
  def.decimals = 2;
  ActionSample sample;
  sample.options = def.control == Control::CONTROL_SELECT ? OPTS : nullptr;
  sample.option_count = def.control == Control::CONTROL_SELECT ? 3 : 0;
  sample.enabled = (cfg & 0x04) != 0;
  sample.has_value = true;
  sample.has_min = (cfg & 0x10) != 0;
  sample.has_max = (cfg & 0x20) != 0;
  sample.min = lo / 4.0f;
  sample.max = hi / 4.0f;
  const bool busy = (cfg & 0x08) != 0;

  // form_value on the exact body (not NUL-terminated: it is length-bounded).
  auto body = fuzz::exact_copy(rest, len);
  auto out = fuzz::exact_buffer(cap);
  const bool found =
      form_value(reinterpret_cast<const char *>(body.get()), len, reinterpret_cast<char *>(out.get()), cap);
  std::string want;
  const bool want_found = reference_form_value(reinterpret_cast<const char *>(body.get()), len, cap, &want);
  FUZZ_CHECK(found == want_found);
  if (found) {
    FUZZ_HIT(portal_form_found);
    FUZZ_CHECK(std::memchr(out.get(), '\0', cap) != nullptr);
    FUZZ_CHECK(std::strlen(reinterpret_cast<char *>(out.get())) < cap && want == reinterpret_cast<char *>(out.get()));
  } else {
    FUZZ_HIT(portal_form_absent);
    FUZZ_CHECK(cap == 0 || out[0] == '\0');
  }

  // Content-Length as the request declares it; an oversized body keeps only ACTION_BODY_MAX bytes.
  const bool oversized = (flags & 0x01) != 0;
  const size_t declared = oversized ? ACTION_BODY_MAX + 1 + over : len;
  const size_t held = oversized && len > ACTION_BODY_MAX ? ACTION_BODY_MAX : len;
  auto json = fuzz::exact_copy(rest, held);
  const ActionOutcome jo =
      evaluate_action_json(def, sample, busy, reinterpret_cast<const char *>(json.get()), oversized ? declared : held);
  check_outcome(def, sample, busy, oversized ? declared : held, jo);
  if (jo.verdict == Verdict::VERDICT_ACCEPT)
    FUZZ_HIT(portal_json_accept);
  else
    FUZZ_HIT(portal_json_refuse);

  // The form value as production hands it over: a std::string (NUL-terminated, may hold NULs).
  auto text = fuzz::exact_buffer(len + 1);
  if (len != 0)
    std::memcpy(text.get(), rest, len);
  text[len] = '\0';
  const char *ctext = reinterpret_cast<const char *>(text.get());
  const bool has_value = (cfg & 0x40) != 0;
  const size_t decoded_len = (cfg & 0x80) ? SIZE_MAX : len;
  const ActionOutcome to = evaluate_action_text(def, sample, busy, has_value, ctext, declared, decoded_len);
  check_outcome(def, sample, busy, declared, to);
  if (to.verdict == Verdict::VERDICT_ACCEPT)
    FUZZ_HIT(portal_text_accept);
  else
    FUZZ_HIT(portal_text_refuse);

  check_route((flags & 0x02) != 0, ctext, (flags & 0x04) != 0, (flags & 0x08) != 0);
  check_after(ctext);
  return 0;
}
