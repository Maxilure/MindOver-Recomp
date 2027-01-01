// =============================================================================
// players/fight_walls.h -- nobody leaves a fight by turning into a mask
// =============================================================================
//
// WHY (2027-01-01, a playtest with four players in split screen: you can stay
// out of battles with one of the players). A fight's purple walls
// (CWorldCombatBarrierBehaviour, findings/26 s.36) stop everybody who walks,
// but turning into a mask rides the nearest partner from any distance: a
// player in the fight could leave it on a partner outside. The original had
// one picture for both players, so the partner was always next to the fight
// and this couldn't come up; it has no teleport into a fight either.
//
// THE RULE: a player on the fight's side of a standing wall can't become the
// mask of a partner on the other side. The other way around stays free: a
// partner outside joins the fight as a mask.
//
// WHEN REFUSED: the game's own "no": its crossed-out button (HUD_360_nopack_
// icon, "no pack", drawn by the co-op corner in the sub-state DISPLAYING_NO_
// EXIT_ERROR) and its sound (FE_SFX backpackNONONO), in that player's corner
// and in their own button look (input/prompt_icons.cpp NO MASK NOW).
//
// WHICH SIDE IS THE FIGHT'S: a wall is made by sub_8222FEF0 from a path of
// the level. A closed path = a ring: the fight is inside it. An open path
// closes a gate: its line, both ends drawn on, cuts the place in two, and the
// fight is on the side of the fight's other gates, or, with one gate only,
// where the player who set it off stands once play goes on.
// =============================================================================
#pragma once

#include <cstdint>

namespace fight_walls {

// May the player standing at `from` become a mask on someone standing at `to`?
// (false = `from` is in the fight and `to` outside.) Game main thread.
bool MayMaskAcross(const float from[3], const float to[3]);

}  // namespace fight_walls
