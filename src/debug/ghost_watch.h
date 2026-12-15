// debug/ghost_watch.h -- who makes a not-joined player's hidden Crash visible (see ghost_watch.cpp)
#pragma once

namespace ghost_watch {
// Every frame on the game thread (the HUD update): warns about a visible Crash
// of a player not in the game.
void Tick();
}  // namespace ghost_watch
