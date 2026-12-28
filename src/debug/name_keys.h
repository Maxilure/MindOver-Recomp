// =============================================================================
// debug/name_keys.h -- the game's 64-bit name keys back to names
// =============================================================================
//
// WHY: the game's objects and level areas ("zones") don't keep their names,
// only a key made from them (object +8, zone +8). A performance report that
// says "slow near 0769883B34D59B7C" helps nobody.
//
// HOW: every name goes through ONE function while the game loads,
// sub_82356F08 (key = key * 0x1003F ^ letter, for each letter). It is wrapped
// here: the name is remembered under the key it became. Nothing of the game
// is in our source or in the download: the names come from the player's own
// disc, while it is read.
//
// Also remembered: every object the game puts into a zone (sub_822E6C90, at
// its birth and when it moves), so "what stands here?" can be answered.
// =============================================================================
#pragma once

#include <cstdint>
#include <string>

namespace name_keys {

// The name behind a key; a key never seen gives its number ("#0769883B34D59B7C").
std::string NameOf(uint64_t key);

// The object nearest to a spot of the world, at most `reach` units away (not
// the players). Empty = none known. Main thread.
std::string ObjectNear(const float position[3], float reach);

}  // namespace name_keys
