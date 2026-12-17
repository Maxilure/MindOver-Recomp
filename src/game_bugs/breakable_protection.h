// game_bugs/breakable_protection.h -- "super Crash": titan-only objects (see breakable_protection.cpp)
#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

namespace breakable_protection {

// A breakable prop's protection was applied (sub_82195AE0, r3 = the prop):
// remembers its damageable, so a hit on it is known to be a breakable's.
// Called from debug/damage_trace.cpp, which owns that function's wrapper.
void NoteApply(uint32_t prop);

// Around one damage message to a damageable (the hit handler sub_82132FF8,
// r3 = the damageable, r5 = the message): a player's OWN character (Crash or
// Coco, not their titan) hitting a breakable prop hits with at most 14.99,
// just under the titan class (15). The hit record's strengths are put back
// when this goes out of scope (the same record reaches other targets).
// fix_titan_only_strength = false: does nothing.
class HitCap {
 public:
  HitCap(const PPCContext& ctx, uint8_t* base);
  ~HitCap();
  HitCap(const HitCap&) = delete;
  HitCap& operator=(const HitCap&) = delete;

 private:
  uint8_t* base_ = nullptr;
  uint32_t hit_ = 0;      // the hit record whose strengths were capped (0 = none)
  uint32_t saved_[2] = {};  // +0x38 strength, +0x5C alternative strength (raw bits)
};

}  // namespace breakable_protection
