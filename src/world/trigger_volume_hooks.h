// =============================================================================
// world/trigger_volume_hooks.h -- ONE owner for CRequirementTriggerVolume's check
// =============================================================================
//
// WHY (2026-12-17): sub_822A6188 = CRequirementTriggerVolume "ready?" (vtable
// 0x82041300 slot 1; r3 = the requirement, +8 its volume; answer in r3's low
// byte, non-zero = someone the requirement counts is inside). Two features wrap
// it: the side prompt's "which volume just turned true" (main:
// input/prompt_icons.cpp, findings/37 s.7.2) and online co-op's "exits stay shut
// while someone is in a menu" (branch multiplayer: net/session_sync.cpp). A game
// function can have only one override: merging the branches would have stopped
// the build (duplicate symbols). This file holds the only override.
//
// THIS FILE IS IDENTICAL ON main AND multiplayer (keep it that way: a merge
// then takes it as is). Feature-specific code never goes in here.
//
// HOW: the original runs first. Then every ANSWER listener (may change ctx.r3,
// e.g. answer "nobody inside"), then every WATCH listener (reads the final
// answer, changes nothing), each group in registration order.
// Register at static initialisation or startup (not thread-safe against calls).
// =============================================================================
#pragma once

#include <cstdint>

struct PPCContext;

namespace trigger_volume_hooks {

using Listener = void (*)(PPCContext& ctx, uint8_t* base, uint32_t requirement);

void AfterCheckAnswer(Listener listener);  // may change ctx.r3
void AfterCheckWatch(Listener listener);   // reads ctx.r3 only

// Registers at static initialisation: `trigger_volume_hooks::Register r(&AfterCheckWatch, &MyFn);`
struct Register {
  Register(void (*add)(Listener), Listener listener) { add(listener); }
};

}  // namespace trigger_volume_hooks
