// =============================================================================
// world/breakable_hooks.h -- ONE owner for the breakable props' two game hooks
// =============================================================================
//
// WHY (2026-12-17): two separate features wrap the same two game functions of
// the script class Breakable (vtable 0x820348EC; findings/61 s.6, findings/72
// s.15):
//   sub_82195AE0  copy the current state's protection (strength_to_hit, ...)
//                 into the prop's damageable (+180)
//   sub_821959F0  slot 21: the prop's update (applies a changed state)
// The "super Crash" fix + its trace (main: debug/damage_trace.cpp,
// game_bugs/breakable_protection.cpp) and online co-op's breakable sync (branch
// multiplayer: net/world_sync.cpp) each defined its OWN REX_FUNC override of
// both. A game function can have only one override: merging the branches would
// have stopped the build (duplicate symbols). Now this file holds the only
// overrides and every feature registers a listener here instead.
//
// THIS FILE IS IDENTICAL ON main AND multiplayer (keep it that way: a merge
// then takes it as is). Feature-specific code never goes in here.
//
// HOW: Before* listeners run in registration order before the original, After*
// listeners after it. `breakable` = the prop (r3 on entry; r3 holds the
// original's return value afterwards, so listeners get the saved one). ctx is
// the call's context: a listener may copy it to call other game functions, and
// a Before listener sees ctx.lr = who called the game function.
// Register at static initialisation or startup (not thread-safe against calls).
// =============================================================================
#pragma once

#include <cstdint>

struct PPCContext;

namespace breakable_hooks {

using Listener = void (*)(PPCContext& ctx, uint8_t* base, uint32_t breakable);

// sub_82195AE0: apply the current state's protection.
void BeforeApply(Listener listener);
void AfterApply(Listener listener);
// sub_821959F0: the prop's update (Breakable slot 21).
void BeforeUpdate(Listener listener);
void AfterUpdate(Listener listener);

// Registers at static initialisation: `breakable_hooks::Register r(&AfterApply, &MyFn);`
struct Register {
  Register(void (*add)(Listener), Listener listener) { add(listener); }
};

}  // namespace breakable_hooks
