// net/pause_quiet.cpp -- see pause_quiet.h.

#include "pause_quiet.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../data/fight_tree.h"
#include "../guest_memory.h"
#include "../players/more_players.h"
#include "state_sync.h"

namespace net::pause_quiet {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kPlaying = 0x825A75A4, kNodeVoice = 0x24, kVoiceVolume = 0x58;
constexpr float kFadeSeconds = 0.3f;

// (game main thread only)
bool g_paused = false;
float g_level = 1.0f;  // what the world's sounds are multiplied by
Clock::time_point g_last{};
struct Volume {
  float own, written;  // the game's value, and what we put there
};
std::unordered_map<uint32_t, Volume> g_voices;
std::unordered_set<uint32_t> g_menu_nodes;  // sounds of the menus

float ReadF(uint8_t* base, uint32_t a) {
  const uint32_t w = guest_memory::WordOr0(base, a);
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}
void WriteF(uint8_t* base, uint32_t a, float f) {
  uint32_t w;
  std::memcpy(&w, &f, 4);
  uint8_t* p = GuestPtr(base, a);
  p[0] = uint8_t(w >> 24), p[1] = uint8_t(w >> 16), p[2] = uint8_t(w >> 8), p[3] = uint8_t(w);
}
std::vector<uint32_t> Nodes(uint8_t* base) {
  std::vector<uint32_t> nodes;
  for (uint32_t n = guest_memory::WordOr0(base, kPlaying); n >= 0x40000000u && nodes.size() < 512; n = guest_memory::WordOr0(base, n)) {
    if (!guest_memory::Readable(n, kNodeVoice + 4)) break;
    nodes.push_back(n);
  }
  return nodes;
}

}  // namespace

void SetPaused(bool paused) {
  if (paused != g_paused) REXLOG_INFO("Online: this PC's pause: the world's sounds {}", paused ? "fade out" : "come back");
  g_paused = paused;
}

void Tick(uint8_t* base) {
  const bool online = net::Active() && more_players::InPlay();
  if (!online) g_paused = false;
  // (A scene that starts for everybody is watched and heard.)
  const int state = fight_tree::CurrentFrontEnd().state;
  const bool quiet = g_paused && !(state >= 517 && state <= 729) && state != 492;
  const auto now = Clock::now();
  const float dt = std::clamp(std::chrono::duration<float>(now - g_last).count(), 0.0f, 0.1f);
  g_last = now;
  if (!quiet && g_level >= 1.0f && g_voices.empty() && g_menu_nodes.empty()) return;
  g_level = std::clamp(g_level + (quiet ? -dt : dt) / kFadeSeconds, 0.0f, 1.0f);

  std::unordered_set<uint32_t> playing;
  const std::vector<uint32_t> nodes = Nodes(base);
  std::erase_if(g_menu_nodes, [&](uint32_t n) { return std::find(nodes.begin(), nodes.end(), n) == nodes.end(); });
  for (const uint32_t node : nodes) {
    if (g_menu_nodes.count(node)) continue;
    const uint32_t voice = guest_memory::WordOr0(base, node + kNodeVoice);
    if (voice < 0x40000000u || !guest_memory::Readable(voice, kVoiceVolume + 4)) continue;
    playing.insert(voice);
    const float here = ReadF(base, voice + kVoiceVolume);
    auto [it, fresh] = g_voices.try_emplace(voice, Volume{here, here});
    if (here != it->second.written) it->second.own = here;  // the game set it meanwhile
    const float wanted = it->second.own * g_level;
    if (here != wanted) WriteF(base, voice + kVoiceVolume, wanted);
    it->second.written = wanted;
  }
  std::erase_if(g_voices, [&](const auto& v) { return !playing.count(v.first); });
  if (g_level >= 1.0f) g_voices.clear();
}

}  // namespace net::pause_quiet

// "Play a front-end sound" (every menu's own go through here): the ones it
// adds to the list are the menu's.
extern "C" REX_FUNC(__imp__sub_82261768);
extern "C" REX_FUNC(sub_82261768) {
  using namespace net::pause_quiet;
  if (!g_paused) {
    __imp__sub_82261768(ctx, base);
    return;
  }
  const std::vector<uint32_t> before = Nodes(base);
  __imp__sub_82261768(ctx, base);
  for (const uint32_t node : Nodes(base)) {
    if (std::find(before.begin(), before.end(), node) == before.end()) g_menu_nodes.insert(node);
  }
}
