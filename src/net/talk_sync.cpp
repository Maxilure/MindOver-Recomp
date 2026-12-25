// =============================================================================
// net/talk_sync.cpp -- see talk_sync.h
// =============================================================================
#include "talk_sync.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/func.h>

#include "../gameplay/talk_skip.h"
#include "../guest_memory.h"
#include "session_sync.h"
#include "state_sync.h"

extern "C" REX_FUNC(__imp__sub_822D71A0);  // fade out everything on a bus (r3 = sounds, r4 = &bus name)

namespace net {
void SendToHost(const uint8_t* data, size_t size, bool reliable);
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
}  // namespace net

namespace net::talk_sync {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kKeepSkip = std::chrono::seconds(3);

bool g_keep_speech = false;     // inside "speak" while another conversation plays
std::atomic<int> g_story_talker{-1};

struct PendingSkip {
  int player;
  uint32_t name;
  int line;
  Clock::time_point at;
};
std::mutex g_mutex;  // g_skips (the network's thread adds)
std::vector<PendingSkip> g_skips;

// --- what gameplay/talk_skip.cpp asks and tells -----------------------------
int LastUser() { return session_sync::LastInteractPlayer(); }
Clock::time_point LastUse() { return session_sync::LastInteractTime(); }
bool Mine(int player) { return player == net::LocalSlot(); }
void Skipped(int player, uint32_t name, int line) {
  const uint8_t pkt[kSkipSize] = {kMsgTalkSkip,        uint8_t(player),     uint8_t(name),
                                  uint8_t(name >> 8), uint8_t(name >> 16), uint8_t(name >> 24),
                                  uint8_t(std::min(line, 255))};
  if (net::IsHost()) {
    net::BroadcastFromHost(pkt, sizeof(pkt), /*reliable=*/true);
  } else {
    net::SendToHost(pkt, sizeof(pkt), /*reliable=*/true);
  }
}
void Line(uint32_t objective, bool before) { g_keep_speech = before && talk_skip::Talking(objective); }
constexpr talk_skip::Session kSession = {LastUser, LastUse, Mine, Skipped, Line};

}  // namespace

int StoryTalker() { return g_story_talker.load(); }

void OnReceive(const uint8_t* data, size_t size) {
  if (size < kSkipSize || data[1] >= 4) return;
  const uint32_t name = uint32_t(data[2]) | uint32_t(data[3]) << 8 | uint32_t(data[4]) << 16 | uint32_t(data[5]) << 24;
  std::lock_guard lock(g_mutex);
  g_skips.push_back({int(data[1]), name, int(data[6]), Clock::now()});
}

void Tick(PPCContext& ctx, uint8_t* base) {
  (void)ctx;
  (void)base;
  const bool online = net::Active();
  static bool was_online = false;
  if (online != was_online) {
    was_online = online;
    talk_skip::SetSession(online ? &kSession : nullptr);
    if (!online) g_keep_speech = false; // (g_locks stay: a talk under way still unlocks what it locked)
  }
  const auto now = Clock::now();
  // Partners' skips: kept a moment, in case their talk starts here a little later.
  std::vector<PendingSkip> skips;
  {
    std::lock_guard lock(g_mutex);
    skips.swap(g_skips);
  }
  for (const PendingSkip& s : skips) {
    if (talk_skip::SkipPartners(s.player, s.name, s.line)) {
      REXLOG_INFO("Online: P{} skipped line {} of their conversation: here too", s.player + 1, s.line);
    } else if (now - s.at < kKeepSkip) {
      std::lock_guard lock(g_mutex);
      g_skips.push_back(s);
    }
  }
  g_story_talker = online ? talk_skip::StoryTalker() : -1;
}

}  // namespace net::talk_sync

// "Silence the speech bus": not when it would cut another player's conversation.
extern "C" REX_FUNC(sub_822D71A0) {
  if (net::talk_sync::g_keep_speech) return;
  __imp__sub_822D71A0(ctx, base);
}
