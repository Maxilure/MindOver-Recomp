// =============================================================================
// world/objective_steps.h -- the level scripts' steps, by class
// =============================================================================
//
// WHAT A LEVEL SCRIPT IS (findings/72 s.16, s.24; findings/70 s.26):
//   The levels run small scripts called OBJECTIVES (CObjective, vtable
//   0x8203EC98): a chain of steps, each an object of one of ~150 classes:
//     CRequirement...  a question that holds the script until it says yes
//                      ("is a player in this trigger volume?")
//     CAction...       something it does ("spawn this enemy", "play a scene")
//     CBooleanAnd/Or/Not/Test, CObjectiveIfThenElseEnd  combine / branch
//   CObjective: +8/+12 its 64-bit name hash, +0x10 the first step, +0x14 the
//   step it stands at (0 = finished), +0x1C flags (0x10 = keep going). A step:
//   +0 vtable, +4 the next step. The runner sub_82281CC8 asks a step's slot 1
//   "may I pass?" (0 / 2 no, 1 yes, 3 restart the script), then runs slot 2
//   and goes on, every frame. The manager (*(0x8259B190) + 68, vtable
//   0x8203F10C): +0x30..+0x34 the scripts running, +0x68 one that runs alone,
//   +0x70..+0x74 scripts started by other scripts.
// =============================================================================
#pragma once

#include <cstdint>
#include <iterator>

namespace objective_steps {

constexpr uint32_t kObjectiveVtable = 0x8203EC98;
constexpr uint32_t kManagerVtable = 0x8203F10C;
constexpr uint32_t kIfThenElse = 0x820414B8;  // +0x10 THEN chain, +0x14 ELSE chain, +0x18 the step it's at

struct Step {
  uint32_t vtable;
  const char* name;
};
inline constexpr Step kSteps[] = {
#include "objective_steps.inc"
};

// The class name of a step's vtable, or nullptr.
inline const char* NameOf(uint32_t vtable) {
  size_t lo = 0, hi = std::size(kSteps);
  while (lo < hi) {
    const size_t mid = (lo + hi) / 2;
    if (kSteps[mid].vtable == vtable) return kSteps[mid].name;
    if (kSteps[mid].vtable < vtable) lo = mid + 1;
    else hi = mid;
  }
  return nullptr;
}

}  // namespace objective_steps
