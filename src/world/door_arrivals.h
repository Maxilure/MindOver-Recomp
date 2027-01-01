// =============================================================================
// world/door_arrivals.h -- a door doesn't send you back the moment you arrive
// =============================================================================
//
// WHY (2027-01-01, a playtest: sometimes going through a loading zone kept
// bringing us back to where we entered, below Uka Uka and in the first room
// on the way to the Magmadon fight; once they had to get off a titan to pass).
// A door of a level is a script: a trigger volume, then "everybody to another
// place" (CActionTeleportActor) or a level change. The designers placed the
// arrival spots clear of the door back for ONE player, the camera's: only that
// player counted (findings/26 s.37). Since any player may use a door
// (coop_any_player_triggers, s.69), a partner who arrives beside them, or a
// wide titan, can stand in the door back already: everybody goes back, and
// there the same happens again.
//
// THE RULE, with two or more players in the game: a player who is inside a
// door's volume when they arrive doesn't count for it until they have stepped
// out of it once. Everybody else does, and so does a door opening later under
// somebody's feet. With one player the original is left alone.
// =============================================================================
#pragma once

#include <cstdint>

namespace door_arrivals {

// The players were just moved to another place (players/victory_scenes.cpp).
void Arrived();

}  // namespace door_arrivals
