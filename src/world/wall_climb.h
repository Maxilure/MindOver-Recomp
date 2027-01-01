// =============================================================================
// world/wall_climb.h -- climbing walls: the wall's edge, and a climb that won't end
// =============================================================================
//
// HOW THE GAME CLIMBS (2027-01-01, read with Ghidra; findings/22 s.16).
// CControllerWallClimbBehaviour (vtable 0x8202A684; Update sub_821160C8):
//   +0x1C   the climb speed's smoother      +0x58  the way from the wall to Crash
//   +0x68   the actor                       +0x70  his stick (pointer to pointer)
//   +0x78   what he touches (two contacts)
//   +0x88   bit 0x40 = climbing (set by the fight tree, sub_821164A8)
// The surfaces are called wall_climb, wall_climb_fence, wall_climb_no_exit.
// "Is he at such a wall?" = sub_821165A8. Two places of the fight tree ask it:
// the climbing state's decision sub_8219E228 (no = exit 26, let go) and the one
// of the air (yes = exit 34, grab). Letting go pushes him 0.3 x (+0x58) away.
//
// THE EDGE (playtest: flips around, unexpected movements where there isn't much
// to climb). Pushing sideways at a wall's edge: one step past it = let go, pushed
// off 0.25 units, back in the air, grabs again 60 ms later, and so on, sinking all
// the while. 7 times a second at 30 fps, 14 at 180 (the grab lasts 3 frames there).
// NOW he stays at the last spot that had a wall, and his stick moves him up and
// down there; pushing the other way, jumping and letting go work as ever. Before
// that he is moved as far as a 30 fps frame would have taken him: a gap that the
// original steps over is stepped over at every frame rate.
//
// A CLIMB WITHOUT END (playtest: getting off a titan, grabbing a wall in the air,
// "goes up infinitely until you touch the ground"). NOT reproduced (40 tries). So:
// everything that can carry him without his stick is watched, and stopped when he
// rises for 0.3 s with the stick at rest: his body's own speed (the jump up a wall,
// sub_821164E0, counts on gravity to end it), and the +0x58 pull, which the contact
// with a fence doesn't refresh (an old value would pull on for ever; it fades out
// now). The log says which one it was: "Wall climb: rising without the stick".
//
// Settings: climb_edge_hold, climb_runaway_guard.
// =============================================================================
#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

namespace wall_climb {

// Around the climb behaviour's Update (ground_physics.cpp has the hook).
void BeforeUpdate(PPCContext& ctx, uint8_t* base, uint32_t climb, double frame_time);
void AfterUpdate(PPCContext& ctx, uint8_t* base, uint32_t climb);

}  // namespace wall_climb
