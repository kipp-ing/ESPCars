// Production RulePatch writers against a thread-aware FreeRTOS boundary.
#include "gateway_core.h"
#include "harness.h"
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace esphome::can_gateway {
static constexpr const char *TAG = "gateway-test";
using TaskHandle_t = std::thread::id;
static TaskHandle_t xTaskGetCurrentTaskHandle() { return std::this_thread::get_id(); }
static thread_local bool in_isr = false;
static bool xPortInIsrContext() { return in_isr; }
static uint32_t now_ms = 2000;
static uint32_t millis() { return now_ms; }
static std::vector<std::string> warnings;
template<typename... Ts> void patch_warn(const char *, const char *format, Ts... args) {
  char text[256];
  if constexpr (sizeof...(args) == 0)
    std::snprintf(text, sizeof(text), "%s", format);
  else
    std::snprintf(text, sizeof(text), format, args...);
  warnings.emplace_back(text);
}
}  // namespace esphome::can_gateway
#define ESP_LOGW(...) patch_warn(__VA_ARGS__)
#include "rule_patch_extracted.h"
using namespace esphome::can_gateway;

namespace {

/// Exposes RulePatch's protected codegen entry points (what GatewayRoute::
/// add_rule() calls) so a test can build a realistic handle.
struct TestPatch : public RulePatch {
  using RulePatch::banks_ptr_;
  using RulePatch::init_;
};

/// A patch shaped the way codegen emits it: byte 1 fully replaced, byte 5
/// nibble-masked, the rest identity, plus a standard-ID replacement.
PatchData codegen_shape() {
  PatchData patch{};
  patch.replace_id = true;
  patch.new_can_id = 0x111;
  patch.new_extended = false;
  patch.and_mask[1] = 0x00;  // mask 0xFF
  patch.or_value[1] = 0x11;
  patch.and_mask[5] = 0x0F;  // mask 0xF0
  patch.or_value[5] = 0x50;
  return patch;
}

}  // namespace

// ---------------------------------------------------------------------------
// RulePatch (extracted from can_gateway.h)
// ---------------------------------------------------------------------------

TEST(rule_patch_set_byte_reapplies_the_codegen_mask) {
  TestPatch patch;
  patch.init_(codegen_shape());

  patch.set_byte(5, 0xFF);  // byte 5 is declared with mask 0xF0
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[5], 0xF0);
  CHECK_EQ(patch.banks_ptr_()->active_patch().and_mask[5], 0x0F);

  // The masked-out bits of the frame therefore survive the patch.
  uint32_t can_id = 0x100;
  bool extended = false;
  uint8_t data[8] = {0, 0, 0, 0, 0, 0x0C, 0, 0};
  apply_patch(patch.banks_ptr_()->active_patch(), can_id, extended, false, data, 8);
  CHECK_EQ(data[5], 0xFC);
}

TEST(rule_patch_set_byte_on_a_fully_replaced_byte) {
  TestPatch patch;
  patch.init_(codegen_shape());

  patch.set_byte(1, 0xA5);  // byte 1 is declared with mask 0xFF
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0xA5);
}

TEST(rule_patch_set_byte_on_an_undeclared_byte_stays_inert) {
  // Byte 0 has identity masks (and 0xFF): whatever is staged is masked to 0, so
  // an out-of-contract set_byte cannot start rewriting payload.
  TestPatch patch;
  patch.init_(codegen_shape());

  patch.set_byte(0, 0xFF);
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[0], 0x00);
  CHECK_EQ(patch.banks_ptr_()->active_patch().and_mask[0], 0xFF);

  uint32_t can_id = 0x100;
  bool extended = false;
  uint8_t data[8] = {0x3C, 0, 0, 0, 0, 0, 0, 0};
  apply_patch(patch.banks_ptr_()->active_patch(), can_id, extended, false, data, 8);
  CHECK_EQ(data[0], 0x3C);
}

TEST(rule_patch_set_byte_out_of_range_is_ignored) {
  TestPatch patch;
  patch.init_(codegen_shape());

  patch.set_byte(MAX_FRAME_DATA_LEN, 0xFF);
  patch.set_byte(200, 0xFF);
  patch.commit();  // nothing was staged, so this must not flip anything either

  const PatchData &active = patch.banks_ptr_()->active_patch();
  CHECK_EQ(active.or_value[1], 0x11);
  CHECK_EQ(active.or_value[5], 0x50);
  CHECK_EQ(active.new_can_id, 0x111u);
}

TEST(rule_patch_set_can_id_masks_to_standard_width) {
  // The guard from the handover: a templated/lambda ID must never be able to
  // hand the hardware an ID wider than the rule's codegen frame type.
  struct Row {
    uint32_t input;
    uint32_t expected;
    const char *tag;
  };
  const Row rows[] = {
      {0x000, 0x000, "zero"},
      {0x123, 0x123, "in range"},
      {MAX_STANDARD_ID, MAX_STANDARD_ID, "max standard"},
      {0x800, 0x000, "one past max"},
      {0x1234, 0x234, "wider value"},
      {0x1FFFFFFF, MAX_STANDARD_ID, "max extended"},
      {0xFFFFFFFF, MAX_STANDARD_ID, "all ones"},
  };
  for (const Row &row : rows) {
    TestPatch patch;
    patch.init_(codegen_shape());  // new_extended == false
    patch.set_can_id(row.input);
    patch.commit();
    CHECK_EQ_MSG(patch.banks_ptr_()->active_patch().new_can_id, row.expected, row.tag);
    CHECK_EQ_MSG(patch.banks_ptr_()->active_patch().new_can_id <= MAX_STANDARD_ID, true, row.tag);
  }
}

TEST(rule_patch_set_can_id_masks_to_extended_width) {
  struct Row {
    uint32_t input;
    uint32_t expected;
    const char *tag;
  };
  const Row rows[] = {
      {0x000, 0x000, "zero"},
      {0x18DAF110, 0x18DAF110, "in range"},
      {MAX_EXTENDED_ID, MAX_EXTENDED_ID, "max extended"},
      {0x20000000, 0x00000000, "one past max"},
      {0xFFFFFFFF, MAX_EXTENDED_ID, "all ones"},
  };
  PatchData shape = codegen_shape();
  shape.new_extended = true;
  for (const Row &row : rows) {
    TestPatch patch;
    patch.init_(shape);
    patch.set_can_id(row.input);
    patch.commit();
    CHECK_EQ_MSG(patch.banks_ptr_()->active_patch().new_can_id, row.expected, row.tag);
    CHECK_EQ_MSG(patch.banks_ptr_()->active_patch().new_can_id <= MAX_EXTENDED_ID, true, row.tag);
  }
}

TEST(rule_patch_set_can_id_keeps_the_codegen_frame_type) {
  // set_can_id must not be able to flip the output frame type — only the value.
  TestPatch patch;
  patch.init_(codegen_shape());
  patch.set_can_id(0x1FFFFFFF);
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().new_extended, false);
  CHECK_EQ(patch.banks_ptr_()->active_patch().replace_id, true);
}

TEST(rule_patch_changes_are_invisible_until_commit) {
  TestPatch patch;
  patch.init_(codegen_shape());

  patch.set_byte(1, 0x77);
  patch.set_can_id(0x2AA);
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x11);
  CHECK_EQ(patch.banks_ptr_()->active_patch().new_can_id, 0x111u);

  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x77);
  CHECK_EQ(patch.banks_ptr_()->active_patch().new_can_id, 0x2AAu);
}

TEST(rule_patch_drives_a_live_rule_through_process_frame) {
  // End to end: a runtime-updatable rule sees the new patch only after commit.
  TestPatch patch;
  patch.init_(codegen_shape());

  RuleEntry rule{};
  rule.match_id = 0x100;
  rule.match_mask = 0x7FF;
  rule.flags = RULE_FLAG_HAS_PATCH;
  rule.banks = patch.banks_ptr_();

  RouteTable table{};
  table.rules = &rule;
  table.rule_count = 1;
  table.default_drop = false;

  uint32_t can_id = 0x100;
  bool extended = false;
  uint8_t data[8] = {0, 0, 0, 0, 0, 0x00, 0, 0};
  CHECK_EQ(process_frame(table, can_id, extended, false, data, 8), FrameAction::FORWARD);
  CHECK_EQ(can_id, 0x111u);
  CHECK_EQ(data[1], 0x11);
  CHECK_EQ(data[5], 0x50);

  patch.set_can_id(0x2BC);
  patch.set_byte(1, 0xEE);
  can_id = 0x100;
  uint8_t data2[8] = {0, 0, 0, 0, 0, 0x00, 0, 0};
  CHECK_EQ(process_frame(table, can_id, extended, false, data2, 8), FrameAction::FORWARD);
  CHECK_EQ(can_id, 0x111u);  // still the old patch: nothing committed yet
  CHECK_EQ(data2[1], 0x11);

  patch.commit();
  can_id = 0x100;
  uint8_t data3[8] = {0, 0, 0, 0, 0, 0x00, 0, 0};
  CHECK_EQ(process_frame(table, can_id, extended, false, data3, 8), FrameAction::FORWARD);
  CHECK_EQ(can_id, 0x2BCu);
  CHECK_EQ(data3[1], 0xEE);
  CHECK_EQ(data3[5], 0x50);  // untouched byte keeps its codegen value
}

// ---------------------------------------------------------------------------
// RulePatch::set_signal — declared modify.signals fields, switchable at runtime
// ---------------------------------------------------------------------------
//
// Field under test (hand-computed): Motorola, start/MSB bit 4, 13 bits -> byte 0
// bits 4..0 (top 5 bits) and byte 1 bits 7..0 (low 8 bits). Codegen declares
// exactly those bits (0x1F in byte 0, 0xFF in byte 1) and starts pass-through.

namespace {
constexpr uint64_t MOTO_DECLARED = 0xFF1Full;

void init_motorola(TestPatch &patch) { patch.init_(PatchData{}, MOTO_DECLARED); }

void apply(const TestPatch &patch, uint8_t *data) {
  uint32_t can_id = 0x1A0;
  bool extended = false;
  apply_patch(patch.banks_ptr_()->active_patch(), can_id, extended, false, data, 8);
}
}  // namespace

TEST(rule_patch_set_signal_stamps_a_motorola_field) {
  TestPatch patch;
  init_motorola(patch);
  CHECK(patch.set_signal(4, 13, true, 0x1234, true));
  patch.commit();
  uint8_t data[8] = {0xE0 | 0x05, 0x99, 0x77, 0, 0, 0, 0, 0};
  apply(patch, data);
  CHECK_EQ(data[0], 0xE0 | 0x12);  // bits 7..5 are not the field's: kept
  CHECK_EQ(data[1], 0x34);
  CHECK_EQ(data[2], 0x77);
}

TEST(rule_patch_set_signal_disable_restores_pass_through) {
  TestPatch patch;
  init_motorola(patch);
  patch.set_signal(4, 13, true, 0x1FFF, true);
  patch.commit();
  patch.set_signal(4, 13, true, 0, false);
  patch.commit();
  const PatchData &active = patch.banks_ptr_()->active_patch();
  for (uint8_t i = 0; i < MAX_FRAME_DATA_LEN; i++) {
    CHECK_EQ(active.and_mask[i], 0xFF);
    CHECK_EQ(active.or_value[i], 0x00);
  }
  uint8_t data[8] = {0xA5, 0x5A, 1, 2, 3, 4, 5, 6};
  const uint8_t expect[8] = {0xA5, 0x5A, 1, 2, 3, 4, 5, 6};
  apply(patch, data);
  CHECK_BYTES(data, expect, 8);
}

TEST(rule_patch_set_signal_value_is_truncated_to_the_field) {
  TestPatch patch;
  init_motorola(patch);
  patch.set_signal(4, 13, true, 0xFFFFFFFFu, true);
  patch.commit();
  uint8_t data[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  apply(patch, data);
  CHECK_EQ(data[0], 0x1F);
  CHECK_EQ(data[1], 0xFF);
}

TEST(rule_patch_set_signal_cannot_leave_the_declared_bits) {
  // Same bits read as Intel from start bit 4 would cover byte 0 bits 4..7 and
  // byte 1 bits 0..7 — bits 5..7 of byte 0 were never declared.
  TestPatch patch;
  init_motorola(patch);
  CHECK(!patch.set_signal(4, 13, false, 0x1FFF, true));
  patch.commit();
  uint8_t data[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  apply(patch, data);
  CHECK_EQ(data[0], 0x10);  // only bit 4 (declared) was stamped in byte 0
  CHECK_EQ(data[1], 0xFF);
}

TEST(rule_patch_set_signal_leaves_codegen_bytes_alone) {
  // A rule with a fixed data byte AND a runtime signal: toggling the signal
  // must not disturb the fixed byte.
  PatchData shape = codegen_shape();  // byte 1 fixed 0x11, byte 5 nibble 0x50
  TestPatch patch;
  // declared: byte 1 = 0xFF (fixed), byte 5 = 0xF0 (fixed), byte 6 = 0xFF (signal)
  patch.init_(shape, 0x00FFF0000000FF00ull);
  patch.set_signal(48, 8, false, 0xC3, true);
  patch.commit();
  patch.set_signal(48, 8, false, 0, false);
  patch.commit();
  const PatchData &active = patch.banks_ptr_()->active_patch();
  CHECK_EQ(active.and_mask[1], 0x00);
  CHECK_EQ(active.or_value[1], 0x11);
  CHECK_EQ(active.and_mask[5], 0x0F);
  CHECK_EQ(active.or_value[5], 0x50);
  CHECK_EQ(active.and_mask[6], 0xFF);
  CHECK_EQ(active.or_value[6], 0x00);
}

TEST(rule_patch_foreign_writer_is_refused_while_loop_reads) {
  TestPatch patch;
  patch.init_(codegen_shape(), 0xFF00);
  warnings.clear();
  std::atomic<bool> started{false}, done{false};
  bool signal_accepted = false;
  std::thread writer([&] {
    started.store(true, std::memory_order_release);
    for (unsigned i = 0; i < 1000; ++i) {
      patch.set_byte(1, 0xA5);
      patch.set_can_id(0x555);
      signal_accepted |= patch.set_signal(8, 8, false, 0xBB, true);
      patch.commit();
    }
    done.store(true, std::memory_order_release);
  });
  while (!started.load(std::memory_order_acquire))
    std::this_thread::yield();
  bool intact = true;
  do {
    const PatchData &active = patch.banks_ptr_()->active_patch();
    intact &= active.new_can_id == 0x111 && active.or_value[1] == 0x11;
  } while (!done.load(std::memory_order_acquire));
  writer.join();
  CHECK(intact);
  CHECK(!signal_accepted);
  CHECK_EQ(warnings.size(), 1u);  // One WARN per second per patch, across all writers.
  if (!warnings.empty())
    CHECK(warnings[0].find("requires ESPHome main-loop task") != std::string::npos);
  patch.commit();  // A refused writer must not even leave changes staged.
  CHECK_EQ(patch.banks_ptr_()->active_patch().new_can_id, 0x111u);
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x11u);
  patch.set_byte(1, 0x33);
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x33u);
}

TEST(rule_patch_first_foreign_refusal_after_boot_warns_once) {
  // Boot-time clock: the "never warned" stamp must not swallow a refusal at t < 1000 ms.
  TestPatch patch;
  patch.init_(codegen_shape(), 0xFF00, 0x123);
  warnings.clear();
  now_ms = 500;
  std::thread writer([&] {
    patch.set_byte(1, 0xA5);
    patch.commit();
  });
  writer.join();
  now_ms = 900;  // still inside the first second: rate-limited, no second WARN
  std::thread again([&] { patch.set_can_id(0x555); });
  again.join();
  now_ms = 2000;
  CHECK_EQ(warnings.size(), 1u);
  if (!warnings.empty()) {
    CHECK(warnings[0].find("requires ESPHome main-loop task") != std::string::npos);
    CHECK(warnings[0].find("0x123") != std::string::npos);  // names the rule
  }
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x11u);
}

TEST(rule_patch_foreign_commit_cannot_publish_loop_stage) {
  TestPatch patch;
  patch.init_(codegen_shape());
  patch.set_byte(1, 0x22);
  std::thread writer([&] { patch.commit(); });
  writer.join();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x11u);
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x22u);
}

TEST(rule_patch_isr_with_loop_handle_cannot_stage_or_commit) {
  TestPatch patch;
  patch.init_(codegen_shape(), 0xFF00);
  warnings.clear();
  in_isr = true;
  patch.set_byte(1, 0xAA);
  patch.set_can_id(0x555);
  bool accepted = patch.set_signal(8, 8, false, 0xBB, true);
  patch.commit();
  in_isr = false;
  CHECK(!accepted);
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x11u);
  CHECK_EQ(patch.banks_ptr_()->active_patch().new_can_id, 0x111u);
  patch.set_byte(1, 0x22);
  in_isr = true;
  patch.commit();
  in_isr = false;
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x11u);
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[1], 0x22u);
  CHECK(warnings.empty());  // Never call a logging API from an ISR refusal.
}
