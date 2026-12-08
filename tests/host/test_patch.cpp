// Freestanding PatchBanks tests; task-bound RulePatch tests live in
// test_glue_gateway_patch.cpp and compile the production class verbatim.

#include "gateway_core.h"
#include "harness.h"

#include <cstdint>

using namespace esphome::can_gateway;

namespace {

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
// PatchBanks
// ---------------------------------------------------------------------------

TEST(banks_init_publishes_to_both_banks) {
  PatchBanks banks;
  banks.init(codegen_shape());

  const PatchData &active = banks.active_patch();
  CHECK_EQ(active.new_can_id, 0x111u);
  CHECK_EQ(active.replace_id, true);
  CHECK_EQ(active.and_mask[1], 0x00);
  CHECK_EQ(active.or_value[1], 0x11);
  CHECK_EQ(active.and_mask[5], 0x0F);
  CHECK_EQ(active.or_value[5], 0x50);
  CHECK_EQ(active.and_mask[0], 0xFF);  // identity elsewhere
  CHECK_EQ(active.or_value[0], 0x00);

  // Both banks hold the initial value, so the first commit after a partial
  // stage cannot expose an uninitialised bank.
  banks.stage().or_value[1] = 0x22;
  banks.commit();
  CHECK_EQ(banks.active_patch().and_mask[5], 0x0F);
  CHECK_EQ(banks.active_patch().or_value[5], 0x50);
}

TEST(banks_commit_without_stage_is_a_no_op) {
  PatchBanks banks;
  banks.init(codegen_shape());
  const PatchData *before = &banks.active_patch();

  banks.commit();
  banks.commit();

  CHECK_EQ(&banks.active_patch(), before);  // no flip happened
  CHECK_EQ(banks.active_patch().new_can_id, 0x111u);
}

TEST(banks_partial_stage_preserves_unstaged_values) {
  PatchBanks banks;
  banks.init(codegen_shape());

  PatchData &staged = banks.stage();
  staged.or_value[1] = 0x99;  // touch one byte only
  banks.commit();

  const PatchData &active = banks.active_patch();
  CHECK_EQ(active.or_value[1], 0x99);
  // Everything the caller did not stage keeps its codegen value.
  CHECK_EQ(active.and_mask[1], 0x00);
  CHECK_EQ(active.and_mask[5], 0x0F);
  CHECK_EQ(active.or_value[5], 0x50);
  CHECK_EQ(active.new_can_id, 0x111u);
  CHECK_EQ(active.replace_id, true);
  CHECK_EQ(active.new_extended, false);
}

TEST(banks_flip_is_atomic_old_visible_until_commit) {
  PatchBanks banks;
  banks.init(codegen_shape());

  PatchData &staged = banks.stage();
  staged.or_value[1] = 0xAA;
  staged.new_can_id = 0x222;

  // Reader side (the RX ISR) still sees the complete old patch.
  CHECK_EQ(banks.active_patch().or_value[1], 0x11);
  CHECK_EQ(banks.active_patch().new_can_id, 0x111u);

  banks.commit();

  // ... and the complete new one afterwards. Both staged fields flip together.
  CHECK_EQ(banks.active_patch().or_value[1], 0xAA);
  CHECK_EQ(banks.active_patch().new_can_id, 0x222u);
}

TEST(banks_reader_never_aliases_the_staging_bank) {
  // The writer must only ever touch the inactive bank: staging must not alias
  // the storage a concurrent reader is reading from.
  PatchBanks banks;
  banks.init(codegen_shape());
  const PatchData *active_before = &banks.active_patch();
  PatchData *staging = &banks.stage();
  CHECK(staging != active_before);

  banks.commit();
  CHECK_EQ(&banks.active_patch(), staging);  // the staged bank became active

  PatchData *staging2 = &banks.stage();
  CHECK(staging2 != staging);
  CHECK_EQ(staging2, active_before);  // and the pair alternates
}

TEST(banks_stage_twice_in_one_cycle_does_not_reseed) {
  PatchBanks banks;
  banks.init(codegen_shape());

  banks.stage().or_value[1] = 0x33;
  banks.stage().or_value[5] = 0x60;  // second call must keep the first write
  banks.commit();

  CHECK_EQ(banks.active_patch().or_value[1], 0x33);
  CHECK_EQ(banks.active_patch().or_value[5], 0x60);
}

TEST(banks_successive_cycles_accumulate) {
  PatchBanks banks;
  banks.init(codegen_shape());

  banks.stage().or_value[1] = 0x01;
  banks.commit();
  banks.stage().or_value[5] = 0x02;
  banks.commit();
  banks.stage().new_can_id = 0x333;
  banks.commit();

  const PatchData &active = banks.active_patch();
  CHECK_EQ(active.or_value[1], 0x01);
  CHECK_EQ(active.or_value[5], 0x02);
  CHECK_EQ(active.new_can_id, 0x333u);
  CHECK_EQ(active.and_mask[5], 0x0F);  // still the codegen mask after 3 cycles
}

TEST(banks_uncommitted_stage_survives_into_the_next_commit) {
  // Sharp edge worth pinning: staging without commit leaves the published patch
  // alone, but the edits are NOT rolled back — the next staging cycle reuses the
  // same bank (staging_ is still set) and the abandoned write ships with the
  // next commit. Documented behaviour of the current code, not an accident of
  // this test; a change to the staging_ flag has to be deliberate.
  PatchBanks banks;
  banks.init(codegen_shape());

  banks.stage().or_value[1] = 0xBB;
  CHECK_EQ(banks.active_patch().or_value[1], 0x11);  // never published

  banks.stage().or_value[5] = 0x70;
  banks.commit();

  CHECK_EQ(banks.active_patch().or_value[5], 0x70);
  CHECK_EQ(banks.active_patch().or_value[1], 0xBB);  // the abandoned edit rides along
}
