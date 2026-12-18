// =============================================================================
// net/achievement_sync.cpp -- see achievement_sync.h
// =============================================================================
#include "achievement_sync.h"

#include <vector>

#include <rex/logging.h>

#include "../achievements/achievements.h"
#include "../cheats/cheats.h"
#include "action_sync.h"
#include "state_sync.h"

namespace net::achievement_sync {

void Announce(uint32_t id) {
  if (!net::Active()) return;
  const int me = net::LocalSlot();
  if (me < 0 || me >= 4) return;
  std::vector<uint8_t> msg(kSize, 0);
  msg[0] = kMsgAchievement;
  msg[1] = uint8_t(me);
  msg[2] = uint8_t(id >> 24), msg[3] = uint8_t(id >> 16), msg[4] = uint8_t(id >> 8), msg[5] = uint8_t(id);
  action_sync::QueueMessage(std::move(msg));  // reliable, host relays (state_sync)
  REXLOG_INFO("Online: achievement {} earned here: the others are told", id);
}

void OnReceive(const uint8_t* data, size_t size) {
  if (size < kSize) return;
  const uint32_t id = uint32_t(data[2]) << 24 | uint32_t(data[3]) << 16 | uint32_t(data[4]) << 8 | data[5];
  if (cheats::AchievementsBlocked()) {
    REXLOG_INFO("Online: achievement {} from player {} not earned here (cheats were used)", id, data[1] + 1);
    return;
  }
  // Our own record decides: new = card + saved; already earned = nothing.
  achievements::Unlock(id, "earned together online");
}

}  // namespace net::achievement_sync
