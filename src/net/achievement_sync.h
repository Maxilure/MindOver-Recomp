// =============================================================================
// net/achievement_sync.h -- online: the MOMENT an achievement is earned is
// shared, the RECORD stays each player's own (2026-12-18): earning one is a
// session event, the stored unlock belongs to that player's game alone.
// =============================================================================
//
// WHY: each PC runs its own copy of the game, but not every trigger fires on
// every PC (the host decides enemies' deaths, a far player's PC may not run
// the area's script). Without this a guest standing next to the host when
// "5 Ratcicles put on ice" happened might never earn it.
//
// THE RULE:
//   * a PC whose game earns an achievement (the game's writer, achievements.cpp
//     sub_82292938) tells the session (kMsgAchievement, host relays), EVEN IF
//     that PC already had it: someone else may not have it yet;
//   * every PC that hears it unlocks it in ITS OWN record (achievements::
//     Unlock): new to that player = their card + jingle, already earned =
//     nothing shown (the record's own rule);
//   * a heard achievement is never announced again (no echo);
//   * cheats used in the session (cheats::AchievementsBlocked) stop it on the
//     sending and on the receiving side, like a local unlock.
// Nothing about the record is ever sent: no lists, no "who has what".
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

namespace net::achievement_sync {

// Any -> host -> all (reliable): [0] type, [1] earner's slot, [2..5] id (BE).
constexpr uint8_t kMsgAchievement = 40;
constexpr size_t kSize = 6;

// This PC's game just earned achievement `id` (game thread): tell the others.
void Announce(uint32_t id);
// Another PC's announcement (network thread).
void OnReceive(const uint8_t* data, size_t size);

}  // namespace net::achievement_sync
