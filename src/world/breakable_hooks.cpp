// =============================================================================
// world/breakable_hooks.cpp -- the only overrides of the Breakable class's
// sub_82195AE0 / sub_821959F0; features listen here (why: breakable_hooks.h)
// =============================================================================
#include "world/breakable_hooks.h"

#include <vector>

#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

extern "C" REX_FUNC(__imp__sub_82195AE0);  // Breakable: copy the current state's protection
extern "C" REX_FUNC(__imp__sub_821959F0);  // Breakable slot 21: update

namespace breakable_hooks {
namespace {

// Function-local statics: registration may run during static initialisation
// of other files, in any order.
std::vector<Listener>& List(int which) {
  static std::vector<Listener> lists[4];
  return lists[which];
}
enum { kBeforeApply, kAfterApply, kBeforeUpdate, kAfterUpdate };

void Run(int which, PPCContext& ctx, uint8_t* base, uint32_t breakable) {
  for (Listener listener : List(which)) listener(ctx, base, breakable);
}

}  // namespace

void BeforeApply(Listener listener) { List(kBeforeApply).push_back(listener); }
void AfterApply(Listener listener) { List(kAfterApply).push_back(listener); }
void BeforeUpdate(Listener listener) { List(kBeforeUpdate).push_back(listener); }
void AfterUpdate(Listener listener) { List(kAfterUpdate).push_back(listener); }

}  // namespace breakable_hooks

extern "C" REX_FUNC(sub_82195AE0) {
  using namespace breakable_hooks;
  const uint32_t breakable = ctx.r3.u32;
  Run(kBeforeApply, ctx, base, breakable);
  __imp__sub_82195AE0(ctx, base);
  Run(kAfterApply, ctx, base, breakable);
}

extern "C" REX_FUNC(sub_821959F0) {
  using namespace breakable_hooks;
  const uint32_t breakable = ctx.r3.u32;
  Run(kBeforeUpdate, ctx, base, breakable);
  __imp__sub_821959F0(ctx, base);
  Run(kAfterUpdate, ctx, base, breakable);
}
