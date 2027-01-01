// =============================================================================
// net/villager_marks.h -- online: the "!" over a villager who has something to
// say is sure to be there (2026-12-31; docs/findings/72 s.31)
// =============================================================================
// REPORT: Coco had no "!" on one PC, yet could be talked to. Not reproduced.
// WHAT THE MARK IS: one message (0x32, state 1) sent once by the level script's
// step CActionSetVillagerFXState (vtable 0x820401D8, run = sub_8229A6B8; +8 the
// villager's name, +0x10 the state) to the actor of that name, a few steps
// after the step that spawned them. Is the actor not found, or not started yet,
// the message is lost, and nothing sends it again. Online a guest's script can
// run those steps in one go (it catches up with the host's, objective_sync.h).
// NOW, in a session, the step's message is sent twice more, 1 and 4 s later,
// unless a later step has set that villager's mark since. (Sent to a villager
// who shows the mark already it changes nothing: checked on screen.)
// =============================================================================
#pragma once
#include <cstdint>
struct PPCContext;
namespace net::villager_marks {
// Once a frame while online, game main thread.
void Tick(PPCContext& ctx, uint8_t* base);
}  // namespace net::villager_marks
