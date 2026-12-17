// =============================================================================
// world/trigger_volume_hooks.cpp -- the only override of sub_822A6188
// (CRequirementTriggerVolume's check); features listen here (why: the header)
// =============================================================================
#include "world/trigger_volume_hooks.h"

#include <vector>

#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

extern "C" REX_FUNC(__imp__sub_822A6188);  // CRequirementTriggerVolume: "ready?"

namespace trigger_volume_hooks {
namespace {

// Function-local statics: registration may run during static initialisation
// of other files, in any order.
std::vector<Listener>& Answers() {
  static std::vector<Listener> list;
  return list;
}
std::vector<Listener>& Watches() {
  static std::vector<Listener> list;
  return list;
}

}  // namespace

void AfterCheckAnswer(Listener listener) { Answers().push_back(listener); }
void AfterCheckWatch(Listener listener) { Watches().push_back(listener); }

}  // namespace trigger_volume_hooks

extern "C" REX_FUNC(sub_822A6188) {
  using namespace trigger_volume_hooks;
  const uint32_t requirement = ctx.r3.u32;
  __imp__sub_822A6188(ctx, base);
  for (Listener listener : Answers()) listener(ctx, base, requirement);
  for (Listener listener : Watches()) listener(ctx, base, requirement);
}
